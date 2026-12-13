/*
 * TemporalInterpolator - source-space frame blending / optical flow.
 *
 * Optical Flow = RIFE 4.9 (arch 4.7).  Network, per output frame:
 *   prep    endpoints -> img0/img1 at network size, padded to 64
 *   scene   32x32 SSIM of the endpoints (scene-cut guard)
 *   encode  f = ConvT(Conv(img, s2)) for both endpoints (4 ch, full size)
 *   4 x IFBlock at scale 8, 4, 2, 1:
 *           pack (warp + downsample) -> conv s2 -> conv s2 -> 8 ResConv
 *           -> ConvT + PixelShuffle -> upsample -> flow += d, mask = m
 *   out     warp both endpoints by the flow, blend by sigmoid(mask)
 *
 * All intermediate tensors live in one storage buffer (the arena) as fp16
 * channel pairs; flow and mask stay fp32.  Arena layout, in uints, for a
 * padded network grid of N pixels:
 *   img0 2N | img1 2N | f0 2N | f1 2N | flow 4N | mask N |
 *   X 10N (block input, then lastconv output) | Y 4N | Z 2N | scene
 */

#include <volk.h>

#include "TemporalInterpolator.h"
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include <vk_mem_alloc.h>

#include "AppPaths.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace fs = std::filesystem;

namespace rt {

namespace {

fs::path findShader(const char* fileName)
{
    const std::vector<fs::path> searchDirs = {
        fs::path(__FILE__).parent_path().parent_path().parent_path() /
            "build" / "shaders",
        fs::current_path() / "shaders",
        fs::current_path().parent_path() / "shaders",
        fs::current_path().parent_path() / "build" / "shaders",
        fs::path("shaders")
    };
    for (const auto& dir : searchDirs) {
        const fs::path candidate = dir / fileName;
        if (fs::exists(candidate)) return candidate;
    }
    return {};
}

struct ArenaLayout {
    uint32_t img0{0}, img1{0}, f0{0}, f1{0}, flow{0}, mask{0};
    uint32_t x{0}, y{0}, z{0}, scene{0};
    uint64_t totalUints{0};
};

ArenaLayout arenaLayoutFor(uint64_t n)
{
    ArenaLayout l;
    uint64_t off = 0;
    auto take = [&off](uint64_t count) {
        const uint64_t at = off;
        off += count;
        return static_cast<uint32_t>(at);
    };
    l.img0 = take(2 * n);
    l.img1 = take(2 * n);
    l.f0 = take(2 * n);
    l.f1 = take(2 * n);
    l.flow = take(4 * n);
    l.mask = take(n);
    l.x = take(10 * n);
    l.y = take(4 * n);
    l.z = take(2 * n);
    l.scene = take(64);
    l.totalUints = off;
    return l;
}

struct ConvPC {
    uint32_t inOff, outOff, wOff, bOff, betaOff;
    int32_t cin, cout, hin, win, hout, wout;
};
struct DeconvPC {
    uint32_t inOff, outOff, wOff, bOff;
    int32_t cin, hin, win;
};
struct PackPC {
    uint32_t outOff, img0Off, img1Off, f0Off, f1Off, flowOff, maskOff;
    int32_t padW, padH, scale, mode;
    float t;
};
struct FlowPC {
    uint32_t convOff, flowOff, maskOff;
    int32_t padW, padH, scale, first;
};
struct PrepPC {
    uint32_t img0Off, img1Off;
    int32_t netW, netH, padW, padH, packedA, packedB;
};
struct ScenePC {
    uint32_t sceneOff;
    int32_t packedA, packedB;
};
struct OutPC {
    uint32_t flowOff, maskOff, sceneOff;
    int32_t outW, outH, netW, netH, padW, padH;
    float t;
    int32_t packedA, packedB;
};
constexpr uint32_t kRifePushBytes = 64;
static_assert(sizeof(ConvPC) <= kRifePushBytes);
static_assert(sizeof(PackPC) <= kRifePushBytes);
static_assert(sizeof(OutPC) <= kRifePushBytes);

constexpr char kWeightsMagic[8] = {'R', 'I', 'F', 'E', '4', '7', 'W', '1'};

uint32_t groups(uint32_t n, uint32_t size) { return (n + size - 1) / size; }

} // namespace

TemporalInterpolator::~TemporalInterpolator()
{
    shutdown();
}

fs::path TemporalInterpolator::modelPath()
{
    return AppPaths::assets() / "models" / "rife" / "rife49.bin";
}

bool TemporalInterpolator::init(Device& device, VmaAllocator allocator)
{
    if (m_initialized) return true;
    m_device = &device;
    m_allocator = allocator;
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(device.physicalDevice(), &props);
    m_maxStorageRange = props.limits.maxStorageBufferRange;

    if (!m_pipelineManager.create(device) ||
        !createDescriptorResources() ||
        !createPipeline()) {
        shutdown();
        return false;
    }

    m_initialized = true;
    if (m_allocator != VK_NULL_HANDLE) {
        m_rifeReady = initRife();
        if (!m_rifeReady)
            spdlog::warn("TemporalInterpolator: RIFE optical flow unavailable; "
                         "Optical Flow uses block matching");
    }
    spdlog::info("TemporalInterpolator initialized ({} descriptor slots, "
                 "optical flow: {})", m_descriptorSets.size(),
                 m_rifeReady ? "RIFE 4.9" : "block matching");
    return true;
}

void TemporalInterpolator::shutdown()
{
    if (!m_device) return;
    const VkDevice dev = m_device->handle();

    m_retired.clear();
    m_arena.destroy();
    m_weights.destroy();
    m_weightsStaging.destroy();
    m_weightsUploadPending = false;
    m_rifeReady = false;
    m_lastSlot = UINT32_MAX;
    m_maxStorageRange = 0;
    if (m_rifePool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(dev, m_rifePool, nullptr);
        m_rifePool = VK_NULL_HANDLE;
    }
    if (m_rifeSetLayout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(dev, m_rifeSetLayout, nullptr);
        m_rifeSetLayout = VK_NULL_HANDLE;
    }
    m_rifeSets.fill(VK_NULL_HANDLE);
    m_rifeLayout = VK_NULL_HANDLE;
    m_pPrep = m_pScene = m_pConvStride2 = m_pConvStride2Leaky =
        m_pConvResidual = m_pDeconvHalf = m_pDeconvFloat = m_pPack =
        m_pFlow = m_pOut = VK_NULL_HANDLE;

    if (m_descriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(dev, m_descriptorPool, nullptr);
        m_descriptorPool = VK_NULL_HANDLE;
    }
    if (m_descriptorSetLayout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(dev, m_descriptorSetLayout, nullptr);
        m_descriptorSetLayout = VK_NULL_HANDLE;
    }
    m_pipelineManager.destroy();
    m_pipeline = VK_NULL_HANDLE;
    m_pipelineLayout = VK_NULL_HANDLE;
    m_descriptorSets.fill(VK_NULL_HANDLE);
    m_initialized = false;
    m_allocator = VK_NULL_HANDLE;
    m_device = nullptr;
}

bool TemporalInterpolator::createDescriptorResources()
{
    const VkDevice dev = m_device->handle();
    VkDescriptorSetLayoutBinding bindings[3]{};

    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    for (uint32_t i = 1; i < 3; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }

    VkDescriptorSetLayoutCreateInfo lci{};
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    lci.bindingCount = 3;
    lci.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(dev, &lci, nullptr,
                                    &m_descriptorSetLayout) != VK_SUCCESS) {
        spdlog::error("TemporalInterpolator: descriptor layout creation failed");
        return false;
    }

    constexpr uint32_t setCount =
        kTemporalMaxLayers * kTemporalSubmissionSlots;
    VkDescriptorPoolSize poolSizes[2]{};
    poolSizes[0].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    poolSizes[0].descriptorCount = setCount;
    poolSizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSizes[1].descriptorCount = setCount * 2;

    VkDescriptorPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pci.maxSets = setCount;
    pci.poolSizeCount = 2;
    pci.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(dev, &pci, nullptr,
                               &m_descriptorPool) != VK_SUCCESS) {
        spdlog::error("TemporalInterpolator: descriptor pool creation failed");
        return false;
    }

    std::array<VkDescriptorSetLayout, setCount> layouts{};
    layouts.fill(m_descriptorSetLayout);
    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = m_descriptorPool;
    ai.descriptorSetCount = setCount;
    ai.pSetLayouts = layouts.data();
    if (vkAllocateDescriptorSets(dev, &ai,
                                 m_descriptorSets.data()) != VK_SUCCESS) {
        spdlog::error("TemporalInterpolator: descriptor allocation failed");
        return false;
    }
    return true;
}

bool TemporalInterpolator::createPipeline()
{
    VkPushConstantRange range{};
    range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    range.offset = 0;
    range.size = sizeof(TemporalInterpolationPushConstants);
    m_pipelineLayout = m_pipelineManager.createLayout(
        {range}, {m_descriptorSetLayout});
    if (m_pipelineLayout == VK_NULL_HANDLE) return false;

    const VkShaderModule shader = loadShaderModule("time_interpolate.comp.spv");
    if (shader == VK_NULL_HANDLE) return false;
    ComputePipelineConfig cfg{};
    cfg.compShader = shader;
    cfg.layout = m_pipelineLayout;
    m_pipeline = m_pipelineManager.createComputePipeline(cfg);
    return m_pipeline != VK_NULL_HANDLE;
}

VkShaderModule TemporalInterpolator::loadShaderModule(const char* fileName)
{
    const fs::path path = findShader(fileName);
    if (path.empty()) {
        spdlog::error("TemporalInterpolator: {} not found", fileName);
        return VK_NULL_HANDLE;
    }
    return m_pipelineManager.loadShader(path);
}

// ── RIFE setup ──────────────────────────────────────────────────────────────

bool TemporalInterpolator::initRife()
{
    return loadRifeWeights() && createRifeDescriptors() &&
           createRifePipelines();
}

bool TemporalInterpolator::loadRifeWeights()
{
    // Offsets (in floats) follow the export order of the converter script:
    // encoder conv, encoder deconv, then per block conv0a, conv0b,
    // 8 x (weight, bias, beta), lastconv.  Conv weights are [Cin][9][Cout],
    // deconv weights [Cin][4][4][24].
    uint32_t off = 0;
    auto take = [&off](uint32_t count) {
        const uint32_t at = off;
        off += count;
        return at;
    };
    m_encConvW = take(3 * 9 * 16);
    m_encConvB = take(16);
    m_encDeconvW = take(16 * 16 * 24);
    m_encDeconvB = take(24);
    constexpr uint32_t kCin[4] = {15, 20, 20, 20};
    constexpr uint32_t kC[4] = {192, 128, 96, 64};
    for (size_t b = 0; b < m_blocks.size(); ++b) {
        RifeBlock& blk = m_blocks[b];
        blk.cin = kCin[b];
        blk.c = kC[b];
        const uint32_t half = blk.c / 2;
        blk.conv0aW = take(blk.cin * 9 * half);
        blk.conv0aB = take(half);
        blk.conv0bW = take(half * 9 * blk.c);
        blk.conv0bB = take(blk.c);
        for (size_t r = 0; r < 8; ++r) {
            blk.resW[r] = take(blk.c * 9 * blk.c);
            blk.resB[r] = take(blk.c);
            blk.resBeta[r] = take(blk.c);
        }
        blk.lastW = take(blk.c * 16 * 24);
        blk.lastB = take(24);
    }
    const uint32_t expected = off;

    const fs::path path = modelPath();
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        spdlog::warn("TemporalInterpolator: RIFE model not found at {}",
                     path.string());
        return false;
    }
    char magic[8]{};
    uint32_t count = 0;
    in.read(magic, sizeof(magic));
    in.read(reinterpret_cast<char*>(&count), sizeof(count));
    if (!in || std::memcmp(magic, kWeightsMagic, sizeof(magic)) != 0 ||
        count != expected) {
        spdlog::error("TemporalInterpolator: {} is not a RIFE 4.7 weight "
                      "file ({} floats, expected {})",
                      path.string(), count, expected);
        return false;
    }
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(count) * sizeof(float);
    if (bytes > m_maxStorageRange) return false;
    if (!m_weightsStaging.create(m_allocator, bytes, BufferUsage::Staging) ||
        !m_weights.create(m_allocator, bytes, BufferUsage::Storage)) {
        spdlog::error("TemporalInterpolator: RIFE weight buffers failed");
        return false;
    }
    void* mapped = m_weightsStaging.map();
    if (!mapped) return false;
    in.read(static_cast<char*>(mapped), static_cast<std::streamsize>(bytes));
    const bool ok = static_cast<bool>(in);
    m_weightsStaging.flush();
    if (!ok) {
        spdlog::error("TemporalInterpolator: {} is truncated", path.string());
        return false;
    }
    m_weightsUploadPending = true;
    return true;
}

bool TemporalInterpolator::createRifeDescriptors()
{
    const VkDevice dev = m_device->handle();
    VkDescriptorSetLayoutBinding bindings[5]{};
    const VkDescriptorType types[5] = {
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    };
    for (uint32_t i = 0; i < 5; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = types[i];
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci{};
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    lci.bindingCount = 5;
    lci.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(dev, &lci, nullptr,
                                    &m_rifeSetLayout) != VK_SUCCESS)
        return false;

    constexpr uint32_t setCount =
        kTemporalMaxLayers * kTemporalSubmissionSlots;
    VkDescriptorPoolSize poolSizes[3]{};
    poolSizes[0] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, setCount * 2};
    poolSizes[1] = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, setCount};
    poolSizes[2] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, setCount * 2};
    VkDescriptorPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.maxSets = setCount;
    pci.poolSizeCount = 3;
    pci.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(dev, &pci, nullptr, &m_rifePool) != VK_SUCCESS)
        return false;

    std::array<VkDescriptorSetLayout, setCount> layouts{};
    layouts.fill(m_rifeSetLayout);
    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = m_rifePool;
    ai.descriptorSetCount = setCount;
    ai.pSetLayouts = layouts.data();
    return vkAllocateDescriptorSets(dev, &ai, m_rifeSets.data()) == VK_SUCCESS;
}

bool TemporalInterpolator::createRifePipelines()
{
    VkPushConstantRange range{};
    range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    range.offset = 0;
    range.size = kRifePushBytes;
    m_rifeLayout = m_pipelineManager.createLayout({range}, {m_rifeSetLayout});
    if (m_rifeLayout == VK_NULL_HANDLE) return false;

    auto make = [this](VkShaderModule module,
                       std::initializer_list<int32_t> constants) {
        if (module == VK_NULL_HANDLE) return VkPipeline{VK_NULL_HANDLE};
        std::vector<VkSpecializationMapEntry> entries;
        std::vector<int32_t> data(constants);
        for (uint32_t i = 0; i < data.size(); ++i)
            entries.push_back({i, i * 4u, 4u});
        VkSpecializationInfo spec{};
        spec.mapEntryCount = static_cast<uint32_t>(entries.size());
        spec.pMapEntries = entries.data();
        spec.dataSize = data.size() * sizeof(int32_t);
        spec.pData = data.data();
        ComputePipelineConfig cfg{};
        cfg.compShader = module;
        cfg.layout = m_rifeLayout;
        cfg.specialization = data.empty() ? nullptr : &spec;
        return m_pipelineManager.createComputePipeline(cfg);
    };

    const VkShaderModule conv = loadShaderModule("rife_conv.comp.spv");
    const VkShaderModule deconv = loadShaderModule("rife_deconv.comp.spv");
    m_pPrep = make(loadShaderModule("rife_prep.comp.spv"), {});
    m_pScene = make(loadShaderModule("rife_scene.comp.spv"), {});
    m_pConvStride2 = make(conv, {2, 0});
    m_pConvStride2Leaky = make(conv, {2, 1});
    m_pConvResidual = make(conv, {1, 2});
    m_pDeconvHalf = make(deconv, {1});
    m_pDeconvFloat = make(deconv, {0});
    m_pPack = make(loadShaderModule("rife_pack.comp.spv"), {});
    m_pFlow = make(loadShaderModule("rife_flow.comp.spv"), {});
    m_pOut = make(loadShaderModule("rife_out.comp.spv"), {});
    for (VkPipeline p : {m_pPrep, m_pScene, m_pConvStride2,
                         m_pConvStride2Leaky, m_pConvResidual, m_pDeconvHalf,
                         m_pDeconvFloat, m_pPack, m_pFlow, m_pOut}) {
        if (p == VK_NULL_HANDLE) return false;
    }
    return true;
}

// ── Buffer lifetime ─────────────────────────────────────────────────────────

void TemporalInterpolator::beginSubmissionSlot(uint32_t slot)
{
    // The caller waited for this slot's prior submission, which also
    // completes earlier work on the same graphics queue. Reclaim even if
    // there is no optical-flow layer in the new frame.
    m_lastSlot = slot;
    std::erase_if(m_retired, [slot](const Retired& r) { return r.slot == slot; });
}

void TemporalInterpolator::retire(Buffer&& buffer)
{
    if (buffer.handle() != VK_NULL_HANDLE)
        m_retired.push_back({std::move(buffer), m_lastSlot});
}

VkDeviceSize TemporalInterpolator::checkedArenaBytes(
    uint32_t width, uint32_t height, VkDeviceSize range, VkDeviceSize available)
{
    if (!width || !height || width > INT32_MAX - 63 || height > INT32_MAX - 63) return 0;
    const uint64_t padded = uint64_t((width + 63) & ~63u) * ((height + 63) & ~63u);
    // Every GLSL offset in the arena is a uint, including the scene guard.
    if (padded > (UINT32_MAX - 64ull) / 29ull) return 0;
    const auto bytes = arenaLayoutFor(padded).totalUints * sizeof(uint32_t);
    return bytes <= range && bytes <= available ? bytes : 0;
}

bool TemporalInterpolator::ensureArena(VkDeviceSize bytes)
{
    if (!bytes || bytes > m_maxStorageRange) return false;
    if (m_arena.handle() != VK_NULL_HANDLE && m_arena.size() >= bytes)
        return true;

    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(m_allocator, budgets);
    const VkPhysicalDeviceMemoryProperties* memory = nullptr;
    vmaGetMemoryProperties(m_allocator, &memory);
    VkDeviceSize available = 0;
    for (uint32_t i = 0; i < memory->memoryHeapCount; ++i) {
        if (!(memory->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
        const auto& heap = budgets[i];
        if (heap.budget > heap.usage)
            available = std::max(available, heap.budget - heap.usage);
    }
    if (bytes > available) return false;
    Buffer fresh;
    if (!fresh.create(m_allocator, bytes, BufferUsage::Storage)) {
        spdlog::error("TemporalInterpolator: RIFE scratch ({} MB) allocation failed", bytes >> 20);
        return false;
    }
    // Keep a previously usable smaller arena if a larger request failed.
    retire(std::move(m_arena));
    m_arena = std::move(fresh);
    spdlog::info("TemporalInterpolator: RIFE scratch {} MB", bytes >> 20);
    return true;
}

// ── Recording ───────────────────────────────────────────────────────────────

bool TemporalInterpolator::render(
    VkCommandBuffer cmd,
    VkImageView outputView,
    const VkDescriptorImageInfo& sourceA,
    const VkDescriptorImageInfo& sourceB,
    uint32_t width, uint32_t height,
    float phase, int32_t mode,
    bool packedA, bool packedB,
    uint32_t submissionSlot,
    uint32_t layerIndex,
    uint64_t maxNetworkPixels)
{
    if (!m_initialized || cmd == VK_NULL_HANDLE ||
        outputView == VK_NULL_HANDLE ||
        sourceA.imageView == VK_NULL_HANDLE ||
        sourceB.imageView == VK_NULL_HANDLE ||
        width == 0 || height == 0 ||
        submissionSlot >= kTemporalSubmissionSlots ||
        layerIndex >= kTemporalMaxLayers) {
        return false;
    }

    if (mode == 2 && m_rifeReady &&
        renderRife(cmd, outputView, sourceA, sourceB, width, height,
                   std::clamp(phase, 0.0f, 1.0f), packedA, packedB,
                   submissionSlot, layerIndex, maxNetworkPixels)) {
        return true;
    }

    const uint32_t descriptorIndex =
        submissionSlot * kTemporalMaxLayers + layerIndex;
    const VkDescriptorSet set = m_descriptorSets[descriptorIndex];

    VkDescriptorImageInfo output{};
    output.imageView = outputView;
    output.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet writes[3]{};
    const VkDescriptorImageInfo infos[3] = {output, sourceA, sourceB};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i == 0
            ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
            : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(m_device->handle(), 3, writes, 0, nullptr);

    TemporalInterpolationPushConstants pc{};
    pc.width = static_cast<int32_t>(width);
    pc.height = static_cast<int32_t>(height);
    pc.phase = std::clamp(phase, 0.0f, 1.0f);
    pc.mode = mode;
    pc.packedA = packedA ? 1 : 0;
    pc.packedB = packedB ? 1 : 0;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            m_pipelineLayout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, m_pipelineLayout,
                       VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    constexpr uint32_t wg = 16;
    vkCmdDispatch(cmd, (width + wg - 1) / wg, (height + wg - 1) / wg, 1);
    return true;
}

bool TemporalInterpolator::renderRife(
    VkCommandBuffer cmd, VkImageView outputView,
    const VkDescriptorImageInfo& sourceA,
    const VkDescriptorImageInfo& sourceB,
    uint32_t width, uint32_t height, float phase,
    bool packedA, bool packedB,
    uint32_t submissionSlot, uint32_t layerIndex,
    uint64_t maxNetworkPixels)
{
    if (m_lastSlot != submissionSlot) beginSubmissionSlot(submissionSlot);
    if (!maxNetworkPixels) return false;
    maxNetworkPixels = std::min(maxNetworkPixels, kMaxNetworkPixels);

    // Network size: the source, scaled down to at most maxNetworkPixels,
    // padded to a multiple of 64 (the 1/8-scale block convolves twice
    // with stride 2).
    const double pixels = static_cast<double>(width) * height;
    const double k = std::min(
        1.0, std::sqrt(static_cast<double>(maxNetworkPixels) / pixels));
    const int32_t netW = std::max<int32_t>(
        1, static_cast<int32_t>(std::lround(width * k)));
    const int32_t netH = std::max<int32_t>(
        1, static_cast<int32_t>(std::lround(height * k)));
    const auto bytes = checkedArenaBytes(netW, netH, m_maxStorageRange, UINT64_MAX);
    if (!ensureArena(bytes)) return false;
    const int32_t padW = (netW + 63) / 64 * 64;
    const int32_t padH = (netH + 63) / 64 * 64;
    const ArenaLayout L = arenaLayoutFor(
        static_cast<uint64_t>(padW) * static_cast<uint64_t>(padH));

    const VkDescriptorSet set =
        m_rifeSets[submissionSlot * kTemporalMaxLayers + layerIndex];
    VkDescriptorBufferInfo weightsInfo{m_weights.handle(), 0, m_weights.size()};
    VkDescriptorBufferInfo arenaInfo{m_arena.handle(), 0, bytes};
    VkDescriptorImageInfo outputInfo{};
    outputInfo.imageView = outputView;
    outputInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet writes[5]{};
    for (uint32_t i = 0; i < 5; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[0].pBufferInfo = &weightsInfo;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &arenaInfo;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[2].pImageInfo = &outputInfo;
    writes[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[3].pImageInfo = &sourceA;
    writes[4].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[4].pImageInfo = &sourceB;
    vkUpdateDescriptorSets(m_device->handle(), 5, writes, 0, nullptr);

    auto barrier = [cmd](VkPipelineStageFlags src, VkAccessFlags srcAccess) {
        VkMemoryBarrier mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = srcAccess;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, src, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
    };

    if (m_weightsUploadPending) {
        VkBufferCopy region{0, 0, m_weights.size()};
        vkCmdCopyBuffer(cmd, m_weightsStaging.handle(), m_weights.handle(),
                        1, &region);
        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        m_weightsUploadPending = false;
        retire(std::move(m_weightsStaging));
    }
    // The arena is shared by every slot and layer: order this run after
    // earlier ones (same queue, so the barrier covers prior submissions).
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_rifeLayout,
                            0, 1, &set, 0, nullptr);
    auto run = [&](VkPipeline pipeline, const void* pc, uint32_t size,
                   uint32_t gx, uint32_t gy, uint32_t gz) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdPushConstants(cmd, m_rifeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           size, pc);
        vkCmdDispatch(cmd, gx, gy, gz);
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT);
    };
    auto conv = [&](VkPipeline pipeline, uint32_t inOff, uint32_t outOff,
                    uint32_t wOff, uint32_t bOff, uint32_t betaOff,
                    int32_t cin, int32_t cout, int32_t hin, int32_t win,
                    int32_t stride) {
        ConvPC pc{inOff, outOff, wOff, bOff, betaOff, cin, cout, hin, win,
                  hin / stride, win / stride};
        run(pipeline, &pc, sizeof(pc), groups(pc.wout, 16),
            groups(pc.hout, 8), groups(static_cast<uint32_t>(cout), 64));
    };
    auto deconv = [&](VkPipeline pipeline, uint32_t inOff, uint32_t outOff,
                      uint32_t wOff, uint32_t bOff,
                      int32_t cin, int32_t hin, int32_t win) {
        DeconvPC pc{inOff, outOff, wOff, bOff, cin, hin, win};
        run(pipeline, &pc, sizeof(pc), groups(win, 16), groups(hin, 16), 1);
    };

    const int32_t pa = packedA ? 1 : 0;
    const int32_t pb = packedB ? 1 : 0;
    PrepPC prep{L.img0, L.img1, netW, netH, padW, padH, pa, pb};
    run(m_pPrep, &prep, sizeof(prep), groups(padW, 16), groups(padH, 16), 1);
    ScenePC scene{L.scene, pa, pb};
    run(m_pScene, &scene, sizeof(scene), 1, 1, 1);

    // Feature encoder: Conv(3 -> 16, s2) then ConvT(16 -> 4), no activation.
    for (const auto [img, feat] : {std::pair{L.img0, L.f0},
                                   std::pair{L.img1, L.f1}}) {
        conv(m_pConvStride2, img, L.y, m_encConvW, m_encConvB, 0,
             3, 16, padH, padW, 2);
        deconv(m_pDeconvHalf, L.y, feat, m_encDeconvW, m_encDeconvB,
               16, padH / 2, padW / 2);
    }

    constexpr int32_t kScales[4] = {8, 4, 2, 1};
    for (size_t b = 0; b < m_blocks.size(); ++b) {
        const RifeBlock& blk = m_blocks[b];
        const int32_t s = kScales[b];
        const int32_t bw = padW / s;
        const int32_t bh = padH / s;
        PackPC pack{L.x, L.img0, L.img1, L.f0, L.f1, L.flow, L.mask,
                    padW, padH, s, b == 0 ? 0 : 1, phase};
        run(m_pPack, &pack, sizeof(pack), groups(bw, 16), groups(bh, 16), 1);

        const int32_t c = static_cast<int32_t>(blk.c);
        conv(m_pConvStride2Leaky, L.x, L.y, blk.conv0aW, blk.conv0aB, 0,
             static_cast<int32_t>(blk.cin), c / 2, bh, bw, 2);
        conv(m_pConvStride2Leaky, L.y, L.z, blk.conv0bW, blk.conv0bB, 0,
             c / 2, c, bh / 2, bw / 2, 2);
        uint32_t cur = L.z;
        uint32_t other = L.y;
        for (size_t r = 0; r < 8; ++r) {
            conv(m_pConvResidual, cur, other, blk.resW[r], blk.resB[r],
                 blk.resBeta[r], c, c, bh / 4, bw / 4, 1);
            std::swap(cur, other);
        }
        deconv(m_pDeconvFloat, cur, L.x, blk.lastW, blk.lastB,
               c, bh / 4, bw / 4);
        FlowPC flow{L.x, L.flow, L.mask, padW, padH, s, b == 0 ? 1 : 0};
        run(m_pFlow, &flow, sizeof(flow), groups(padW, 16), groups(padH, 16), 1);
    }

    OutPC out{L.flow, L.mask, L.scene,
              static_cast<int32_t>(width), static_cast<int32_t>(height),
              netW, netH, padW, padH, phase, pa, pb};
    run(m_pOut, &out, sizeof(out), groups(width, 16), groups(height, 16), 1);
    return true;
}

} // namespace rt
