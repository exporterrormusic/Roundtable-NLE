/*
 * Nv12Converter — decoded YUV pictures to RGB, on the GPU.
 *
 * One compute dispatch upsamples the chroma, applies the colour matrix and
 * scales to the output size. A picture's planes come from CPU memory, through
 * this converter's staging buffer, or are read where they lie: in a buffer
 * CUDA filled, or in the GpuPictureMemory they were decoded into.
 *
 * The numbers for that come from the source's own matrix, range and bit depth.
 * describe() turns down pixel formats that are not YUV in one of the layouts
 * below, for the CPU to convert. HDR gets no tone mapping, there or here.
 *
 * A converter has one set of textures, one descriptor set per shader and one
 * staging buffer, so its previous conversion must have finished on the GPU
 * before the next is recorded: convertAndReadback() waits, and a prefetch
 * worker has one conversion in flight at a time.
 */

#pragma once

#include "GpuTeardownMode.h"
#include "decode/PlanarFormat.h"
#include "decode/VideoDecoder.h"   // ColorConversion

#include "vulkan/Buffer.h"
#include "vulkan/Texture.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>
#include <vulkan/vulkan.h>

namespace rt {

class Allocator;
class CommandPool;
class Device;

class Nv12Converter
{
public:
    enum class Layout : uint8_t
    {
        Nv12,      ///< 8-bit 4:2:0, chroma interleaved
        P010,      ///< the same in 16-bit words, the value in their high bits
        Planar     ///< see PlanarFormat.h
    };

    enum class Output : uint8_t
    {
        Bgra8,     ///< 4 bytes per pixel, in Qt's ARGB32 order
        Rgba16f    ///< 8 bytes per pixel, straight alpha
    };

    struct Plane
    {
        const uint8_t* data{nullptr};
        int            linesize{0};             ///< bytes from one row to the next
        /// Set when the GPU can read the plane where it lies. The buffer must
        /// then outlive the conversion.
        VkBuffer       buffer{VK_NULL_HANDLE};
        VkDeviceSize   offset{0};
    };

    struct Picture
    {
        Layout               layout{Layout::Nv12};
        uint32_t             width{0};
        uint32_t             height{0};
        std::array<Plane, 4> planes{};
        PlanarFormat         planar;            ///< for Planar
        ColorConversion      color;
    };

    /// Whether a shader takes pictures in this AVPixelFormat.
    [[nodiscard]] static bool handles(int avPixelFormat) noexcept;

    /// `decoded`, a picture in CPU memory, the way record() takes it. False
    /// when no shader handles its pixel format.
    [[nodiscard]] static bool describe(const DecodedFrame& decoded,
                                       const ColorConversion& color,
                                       Picture& picture) noexcept;

    Nv12Converter() = default;
    ~Nv12Converter();

    Nv12Converter(const Nv12Converter&) = delete;
    Nv12Converter& operator=(const Nv12Converter&) = delete;

    /// The arguments must outlive this converter, or its shutdown().
    void init(Device& device, Allocator& allocator, CommandPool& cmdPool,
              VkQueue computeQueue);
    void shutdown(GpuTeardownMode mode = GpuTeardownMode::DeviceWide);

    /// Record the conversion of `picture` to outputTexture(output) at
    /// dstW x dstH, which leaves that texture in the GENERAL layout, ready for
    /// shader and transfer reads. Nothing is submitted. False, with nothing
    /// recorded, when it can't be done.
    bool record(VkCommandBuffer cmd, const Picture& picture,
                uint32_t dstW, uint32_t dstH, Output output);

    /// Valid from record() until the next record() for the same output.
    [[nodiscard]] const Texture& outputTexture(Output output) const noexcept
    {
        return m_outputs[static_cast<size_t>(output)];
    }

    /// Convert, wait, and copy the pixels to CPU memory with the rows tightly
    /// packed. Callers on different threads take turns.
    bool convertAndReadback(const Picture& picture, uint32_t dstW, uint32_t dstH,
                            Output output, std::vector<uint8_t>& outPixels);

private:
    struct Program
    {
        VkDescriptorSetLayout setLayout{VK_NULL_HANDLE};
        VkDescriptorPool      pool{VK_NULL_HANDLE};
        VkDescriptorSet       set{VK_NULL_HANDLE};
        VkPipelineLayout      layout{VK_NULL_HANDLE};
        VkPipeline            pipeline{VK_NULL_HANDLE};
        bool                  tried{false};
    };
    static constexpr size_t kPrograms = 4;

    bool createProgram(size_t index);
    void destroyProgram(Program& program);
    bool ensureTexture(Texture& texture, uint32_t width, uint32_t height,
                       VkFormat format, VkImageUsageFlags usage);

    Device*      m_device{nullptr};
    Allocator*   m_allocator{nullptr};
    CommandPool* m_cmdPool{nullptr};
    VkQueue      m_queue{VK_NULL_HANDLE};

    std::array<Program, kPrograms> m_programs;   // created on first use
    std::array<Texture, 4>         m_planes;
    std::array<Texture, 2>         m_outputs;    // by Output
    Buffer                         m_staging;    // grows to the largest picture

    Buffer                         m_readback;   // synchronous CPU output only

    std::mutex m_apiMutex;   // convertAndReadback()
};

} // namespace rt
