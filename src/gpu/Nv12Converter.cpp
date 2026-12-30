/*
 * Nv12Converter.cpp — see Nv12Converter.h.
 */

#include <volk.h>
#include "Nv12Converter.h"
#include "GpuContext.h"

#include "vulkan/Allocator.h"
#include "vulkan/CommandPool.h"
#include "vulkan/Device.h"
#include "vulkan/Pipeline.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iterator>

#ifdef ROUNDTABLE_HAS_FFMPEG
extern "C" {
#include <libavutil/pixfmt.h>
}
#endif

namespace rt {

namespace {

using Layout = Nv12Converter::Layout;
using Output = Nv12Converter::Output;

struct ProgramDef
{
    bool        planar;
    Output      output;
    const char* shader;
    uint32_t    samplers;    // one per plane, from binding 0; the output image comes next
};

constexpr ProgramDef kProgramDefs[] = {
    {false, Output::Bgra8,   "semiplanar_to_bgra.comp.spv",    2},
    {false, Output::Rgba16f, "semiplanar_to_rgba16f.comp.spv", 2},
    {true,  Output::Bgra8,   "planar_to_bgra.comp.spv",        4},
    {true,  Output::Rgba16f, "planar_to_rgba16f.comp.spv",     4},
};
constexpr uint32_t kMaxBindings = 5;

/// yuv_to_rgb.glsl explains the fields after the size.
struct PushConstants
{
    int32_t width{0};
    int32_t height{0};
    float   lumaOffset{0.0f}, lumaScale{0.0f};
    float   chromaOffset{0.0f}, chromaScale{0.0f};
    float   alphaScale{0.0f};
    float   crToR{0.0f}, cbToG{0.0f}, crToG{0.0f}, cbToB{0.0f};
};
static_assert(sizeof(PushConstants) == 44);

/// The code values swscale uses, so that a clip's frames look the same whichever
/// side converted them: the 8-bit ones times 2^(bits-8), full range included.
void setNumbers(PushConstants& pc, const Nv12Converter::Picture& picture)
{
    const ColorConversion& color = picture.color;
    // What one step of an 8-bit code value is, as a sample value.
    double step = 1.0 / 255.0;
    if (picture.layout == Layout::P010) {
        step = 256.0 / 65535.0;
    } else if (picture.layout == Layout::Planar) {
        const int    bits = picture.planar.bitDepth;
        const double top  = bits > 8 ? 65535.0 : 255.0;
        step = static_cast<double>(1 << (bits - 8)) / top;
        if (picture.planar.hasAlpha)
            pc.alphaScale = static_cast<float>(top / ((1 << bits) - 1));
    }
    const double luma   = color.fullRange ? 255.0 : 219.0;
    const double chroma = color.fullRange ? 255.0 : 224.0;
    pc.lumaOffset   = static_cast<float>(color.fullRange ? 0.0 : 16.0 * step);
    pc.lumaScale    = static_cast<float>(1.0 / (luma * step));
    pc.chromaOffset = static_cast<float>(128.0 * step);
    pc.chromaScale  = static_cast<float>(1.0 / (chroma * step));

    double kr = 0.2126, kb = 0.0722;   // BT.709
    if (color.matrix == ColorMatrix::BT601)       { kr = 0.299;  kb = 0.114; }
    else if (color.matrix == ColorMatrix::BT2020) { kr = 0.2627; kb = 0.0593; }
    const double kg = 1.0 - kr - kb;
    pc.crToR = static_cast<float>(2.0 * (1.0 - kr));
    pc.cbToB = static_cast<float>(2.0 * (1.0 - kb));
    pc.cbToG = static_cast<float>(2.0 * kb * (1.0 - kb) / kg);
    pc.crToG = static_cast<float>(2.0 * kr * (1.0 - kr) / kg);
}

struct PlaneShape
{
    uint32_t width{0};
    uint32_t height{0};
    uint32_t texelBytes{0};
    VkFormat format{VK_FORMAT_UNDEFINED};
};

struct PictureShape
{
    uint32_t                  planes{0};
    std::array<PlaneShape, 4> plane{};
};

PictureShape shapeOf(const Nv12Converter::Picture& picture)
{
    const uint32_t w = picture.width, h = picture.height;
    switch (picture.layout) {
        case Layout::Nv12:
            return {2, {{{w, h, 1, VK_FORMAT_R8_UNORM},
                         {(w + 1) / 2, (h + 1) / 2, 2, VK_FORMAT_R8G8_UNORM}}}};
        case Layout::P010:
            return {2, {{{w, h, 2, VK_FORMAT_R16_UNORM},
                         {(w + 1) / 2, (h + 1) / 2, 4, VK_FORMAT_R16G16_UNORM}}}};
        case Layout::Planar: {
            const auto shrink = [](uint32_t size, int shift) {   // rounded up
                return (size + (1u << shift) - 1) >> shift;
            };
            const bool wide = picture.planar.bitDepth > 8;
            const PlaneShape full{w, h, wide ? 2u : 1u,
                                  wide ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM};
            const PlaneShape chroma{shrink(w, picture.planar.chromaShiftW),
                                    shrink(h, picture.planar.chromaShiftH),
                                    full.texelBytes, full.format};
            return {picture.planar.hasAlpha ? 4u : 3u, {{full, chroma, chroma, full}}};
        }
    }
    return {};
}

/// Row by row, which leaves out the decoder's padding and takes pictures that
/// are stored bottom-up.
void copyRows(uint8_t* to, const Nv12Converter::Plane& plane,
              size_t rowBytes, uint32_t rows)
{
    for (uint32_t row = 0; row < rows; ++row)
        std::memcpy(to + row * rowBytes,
                    plane.data + static_cast<ptrdiff_t>(row) * plane.linesize, rowBytes);
}

} // namespace

// ── describe ────────────────────────────────────────────────────────────────

#ifdef ROUNDTABLE_HAS_FFMPEG
/// Sets the picture's layout; the number of planes, or 0 when no shader takes
/// this format.
static uint32_t setLayout(Nv12Converter::Picture& picture, int avPixelFormat) noexcept
{
    if (avPixelFormat == AV_PIX_FMT_NV12) {
        picture.layout = Layout::Nv12;
        return 2;
    }
    if (avPixelFormat == AV_PIX_FMT_P010LE || avPixelFormat == AV_PIX_FMT_P016LE) {
        picture.layout = Layout::P010;
        return 2;
    }
    if (const auto planar = planarYuv(avPixelFormat)) {
        picture.layout = Layout::Planar;
        picture.planar = *planar;
        return planar->hasAlpha ? 4 : 3;
    }
    return 0;
}
#endif

bool Nv12Converter::handles(int avPixelFormat) noexcept
{
#ifdef ROUNDTABLE_HAS_FFMPEG
    Picture picture;
    return setLayout(picture, avPixelFormat) > 0;
#else
    (void)avPixelFormat;
    return false;
#endif
}

bool Nv12Converter::describe(const DecodedFrame& decoded, const ColorConversion& color,
                             Picture& picture) noexcept
{
#ifdef ROUNDTABLE_HAS_FFMPEG
    if (decoded.isHardware || decoded.width == 0 || decoded.height == 0) return false;
    int format = decoded.rawFormat;
    if (format < 0) {
        if (decoded.format == PixelFormat::NV12)         format = AV_PIX_FMT_NV12;
        else if (decoded.format == PixelFormat::YUV420P) format = AV_PIX_FMT_YUV420P;
        else return false;
    }

    picture = {};
    const uint32_t planes = setLayout(picture, format);
    if (planes == 0) return false;

    picture.width  = decoded.width;
    picture.height = decoded.height;
    picture.color  = color;
    for (uint32_t i = 0; i < planes; ++i) {
        if (!decoded.data[i]) return false;
        picture.planes[i].data     = decoded.data[i];
        picture.planes[i].linesize = decoded.linesize[i];
    }
    return true;
#else
    (void)decoded; (void)color; (void)picture;
    return false;
#endif
}

// ── Lifecycle ───────────────────────────────────────────────────────────────

Nv12Converter::~Nv12Converter()
{
    shutdown();
}

void Nv12Converter::init(Device& device, Allocator& allocator, CommandPool& cmdPool,
                         VkQueue computeQueue)
{
    m_device    = &device;
    m_allocator = &allocator;
    m_cmdPool   = &cmdPool;
    m_queue     = computeQueue;
}

void Nv12Converter::shutdown(GpuTeardownMode mode)
{
    if (!m_device) return;
    const VkDevice device = m_device->handle();
    if (mode == GpuTeardownMode::DeviceWide && device &&
        GpuContext::get().gpuState() == GpuState::Healthy)
        vkDeviceWaitIdle(device);

    for (Program& program : m_programs) destroyProgram(program);
    for (Texture& texture : m_planes)   texture.destroy();
    for (Texture& texture : m_outputs)  texture.destroy();
    m_staging.destroy();
    m_readback.destroy();

    m_device    = nullptr;
    m_allocator = nullptr;
    m_cmdPool   = nullptr;
    m_queue     = VK_NULL_HANDLE;
}

bool Nv12Converter::createProgram(size_t index)
{
    static_assert(std::size(kProgramDefs) == kPrograms);
    const ProgramDef& def = kProgramDefs[index];
    Program& program = m_programs[index];
    const VkDevice device = m_device->handle();

    VkDescriptorSetLayoutBinding bindings[kMaxBindings]{};
    for (uint32_t i = 0; i <= def.samplers; ++i) {
        bindings[i].binding         = i;
        bindings[i].descriptorType  = i < def.samplers
            ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo setLayoutInfo{};
    setLayoutInfo.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    setLayoutInfo.bindingCount = def.samplers + 1;
    setLayoutInfo.pBindings    = bindings;
    if (vkCreateDescriptorSetLayout(device, &setLayoutInfo, nullptr,
                                    &program.setLayout) != VK_SUCCESS)
        return false;

    const VkDescriptorPoolSize poolSizes[] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, def.samplers},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
    };
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets       = 1;
    poolInfo.poolSizeCount = static_cast<uint32_t>(std::size(poolSizes));
    poolInfo.pPoolSizes    = poolSizes;
    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &program.pool) != VK_SUCCESS)
        return false;

    VkDescriptorSetAllocateInfo setInfo{};
    setInfo.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    setInfo.descriptorPool     = program.pool;
    setInfo.descriptorSetCount = 1;
    setInfo.pSetLayouts        = &program.setLayout;
    if (vkAllocateDescriptorSets(device, &setInfo, &program.set) != VK_SUCCESS)
        return false;

    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushConstants)};
    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount         = 1;
    layoutInfo.pSetLayouts            = &program.setLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges    = &push;
    if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &program.layout) != VK_SUCCESS)
        return false;

    const VkShaderModule shader = loadShaderModule(device, def.shader);
    if (shader == VK_NULL_HANDLE) return false;
    VkComputePipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType        = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipelineInfo.stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipelineInfo.stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
    pipelineInfo.stage.module = shader;
    pipelineInfo.stage.pName  = "main";
    pipelineInfo.layout       = program.layout;
    const VkResult result = vkCreateComputePipelines(
        device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &program.pipeline);
    vkDestroyShaderModule(device, shader, nullptr);
    return result == VK_SUCCESS;
}

void Nv12Converter::destroyProgram(Program& program)
{
    const VkDevice device = m_device->handle();
    // Each of these ignores a null handle; the pool frees its set.
    vkDestroyPipeline(device, program.pipeline, nullptr);
    vkDestroyPipelineLayout(device, program.layout, nullptr);
    vkDestroyDescriptorPool(device, program.pool, nullptr);
    vkDestroyDescriptorSetLayout(device, program.setLayout, nullptr);
    program = {};
}

bool Nv12Converter::ensureTexture(Texture& texture, uint32_t width, uint32_t height,
                                  VkFormat format, VkImageUsageFlags usage)
{
    if (texture.image() != VK_NULL_HANDLE && texture.width() == width &&
        texture.height() == height && texture.format() == format)
        return true;
    texture.destroy();
    TextureConfig config;
    config.width  = width;
    config.height = height;
    config.format = format;
    config.usage  = usage;
    return texture.create(m_allocator->handle(), m_device->handle(), config);
}

// ── Conversion ──────────────────────────────────────────────────────────────

bool Nv12Converter::record(VkCommandBuffer cmd, const Picture& picture,
                           uint32_t dstW, uint32_t dstH, Output output)
{
    if (!m_device || cmd == VK_NULL_HANDLE || dstW == 0 || dstH == 0) return false;

    // Everything that can fail comes before the first recorded command.

    const auto def = std::find_if(
        std::begin(kProgramDefs), std::end(kProgramDefs), [&](const ProgramDef& d) {
            return d.planar == (picture.layout == Layout::Planar) && d.output == output;
        });
    if (def == std::end(kProgramDefs)) return false;
    const size_t index = static_cast<size_t>(def - std::begin(kProgramDefs));
    Program& program = m_programs[index];
    if (!program.tried) {
        if (!createProgram(index)) {
            spdlog::warn("Nv12Converter: {} is unusable; the CPU converts these frames",
                         def->shader);
            destroyProgram(program);
        }
        program.tried = true;
    }
    if (program.pipeline == VK_NULL_HANDLE) return false;

    const PictureShape shape = shapeOf(picture);
    std::array<bool, 4>         inPlace{};
    std::array<VkDeviceSize, 4> stagingOffset{};
    VkDeviceSize                stagingBytes = 0;
    for (uint32_t i = 0; i < shape.planes; ++i) {
        const Plane&      plane = picture.planes[i];
        const PlaneShape& s     = shape.plane[i];
        if (s.width == 0 || s.height == 0) return false;
        const int64_t rowBytes = static_cast<int64_t>(s.width) * s.texelBytes;
        inPlace[i] = plane.buffer != VK_NULL_HANDLE && plane.linesize >= rowBytes &&
                     plane.linesize % static_cast<int>(s.texelBytes) == 0 &&
                     plane.offset % s.texelBytes == 0;
        if (inPlace[i]) continue;
        if (!plane.data || std::abs(plane.linesize) < rowBytes) return false;
        constexpr VkDeviceSize kAlign = 256;
        stagingOffset[i] = stagingBytes;
        stagingBytes += (static_cast<VkDeviceSize>(rowBytes) * s.height + kAlign - 1) &
                        ~(kAlign - 1);
    }

    uint8_t* staging = nullptr;
    if (stagingBytes > 0) {
        if (m_staging.size() < stagingBytes &&
            !m_staging.create(m_allocator->handle(), stagingBytes, BufferUsage::Staging))
            return false;
        staging = static_cast<uint8_t*>(m_staging.map());
        if (!staging) return false;
    }

    for (uint32_t i = 0; i < shape.planes; ++i) {
        const PlaneShape& s = shape.plane[i];
        if (!ensureTexture(m_planes[i], s.width, s.height, s.format,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            return false;
    }
    Texture& target = m_outputs[static_cast<size_t>(output)];
    if (!ensureTexture(target, dstW, dstH,
                       output == Output::Rgba16f ? VK_FORMAT_R16G16B16A16_SFLOAT
                                                 : VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return false;

    // ── Upload the planes ───────────────────────────────────────────────

    for (uint32_t i = 0; i < shape.planes; ++i) {
        const Plane&      plane = picture.planes[i];
        const PlaneShape& s     = shape.plane[i];
        if (inPlace[i]) {
            m_planes[i].recordUploadFromBuffer(
                cmd, plane.buffer, plane.offset,
                static_cast<uint32_t>(plane.linesize) / s.texelBytes);
        } else {
            copyRows(staging + stagingOffset[i], plane,
                     static_cast<size_t>(s.width) * s.texelBytes, s.height);
            m_planes[i].recordUploadFromBuffer(cmd, m_staging.handle(), stagingOffset[i], 0);
        }
    }
    if (staging) m_staging.flush(stagingBytes, 0);

    // ── Dispatch ────────────────────────────────────────────────────────

    VkImageMemoryBarrier toStorage{};
    toStorage.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toStorage.dstAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;
    toStorage.oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;   // every pixel is rewritten
    toStorage.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
    toStorage.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toStorage.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toStorage.image               = target.image();
    toStorage.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &toStorage);

    VkDescriptorImageInfo images[kMaxBindings]{};
    VkWriteDescriptorSet  writes[kMaxBindings]{};
    for (uint32_t i = 0; i <= def->samplers; ++i) {
        const bool sampler = i < def->samplers;
        if (sampler) {
            // A picture without alpha leaves the last sampler over; it needs
            // something valid bound all the same.
            images[i] = m_planes[i < shape.planes ? i : 0].descriptorInfo();
        } else {
            images[i].imageView   = target.imageView();
            images[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        writes[i].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet          = program.set;
        writes[i].dstBinding      = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType  = sampler ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                            : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo      = &images[i];
    }
    vkUpdateDescriptorSets(m_device->handle(), def->samplers + 1, writes, 0, nullptr);

    PushConstants pc;
    pc.width  = static_cast<int32_t>(dstW);
    pc.height = static_cast<int32_t>(dstH);
    setNumbers(pc, picture);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, program.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, program.layout,
                            0, 1, &program.set, 0, nullptr);
    vkCmdPushConstants(cmd, program.layout, VK_SHADER_STAGE_COMPUTE_BIT,
                       0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (dstW + 15) / 16, (dstH + 15) / 16, 1);

    VkMemoryBarrier written{};
    written.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    written.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    written.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &written, 0, nullptr, 0, nullptr);
    return true;
}

bool Nv12Converter::convertAndReadback(const Picture& picture, uint32_t dstW, uint32_t dstH,
                                       Output output, std::vector<uint8_t>& outPixels)
{
    std::lock_guard lock(m_apiMutex);
    if (!m_cmdPool || !m_allocator || !dstW || !dstH) return false;

    // One submission and fence for both conversion and readback. Reuse the
    // host-cached allocation across frames, bounded per converter to UHD.
    const VkDeviceSize pixels = static_cast<VkDeviceSize>(dstW) * dstH;
    const uint32_t texelBytes = output == Output::Rgba16f ? 8u : 4u;
    if (pixels > outPixels.max_size() / texelBytes) return false;
    const VkDeviceSize bytes = pixels * texelBytes;
    Buffer temporary;
    auto& staging = bytes <= 64ull * 1024 * 1024 ? m_readback : temporary;
    if (staging.size() < bytes &&
        !staging.create(m_allocator->handle(), bytes, BufferUsage::Readback))
        return false;
    const auto* mapped = static_cast<const uint8_t*>(staging.map());
    if (!mapped) return false;

    const VkCommandBuffer cmd = m_cmdPool->beginSingleTime();
    if (!cmd) return false;
    if (!record(cmd, picture, dstW, dstH, output)) {
        m_cmdPool->freeBuffer(cmd);
        return false;
    }
    m_outputs[static_cast<size_t>(output)].recordReadback(
        cmd, staging.handle(), VK_IMAGE_LAYOUT_GENERAL);
    if (!m_cmdPool->endSingleTime(cmd, m_queue)) return false;
    staging.invalidate(bytes);
    outPixels.assign(mapped, mapped + static_cast<size_t>(bytes));
    return true;
}

} // namespace rt
