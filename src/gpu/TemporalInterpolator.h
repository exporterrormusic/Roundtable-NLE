/*
 * TemporalInterpolator - GPU synthesis of retimed video frames.
 *
 * Frame blending and optical-flow interpolation run in source-pixel space,
 * before the clip effect chain and before the clip's viewport transform.
 * Descriptor sets are partitioned by submission-ring slot so recording frame
 * N cannot rewrite descriptors still referenced by an in-flight frame.
 *
 * Optical Flow runs RIFE (Practical-RIFE 4.9, arch 4.7, MIT) as a chain of
 * Vulkan compute dispatches: a neural intermediate-flow network estimates
 * the motion from the in-between instant to both endpoints plus an
 * occlusion-aware blend mask, then both frames are backward-warped and
 * blended.  The weights live in assets/models/rife/rife49.bin; without them
 * Optical Flow falls back to the older block-matching shader.
 */

#pragma once

#include "vulkan/Buffer.h"
#include "vulkan/Device.h"
#include "vulkan/Pipeline.h"

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace rt {

inline constexpr uint32_t kTemporalMaxLayers = 32;
inline constexpr uint32_t kTemporalSubmissionSlots = 3;

struct TemporalInterpolationPushConstants
{
    int32_t width{0};
    int32_t height{0};
    float   phase{0.0f};
    int32_t mode{0};       // 1 = frame blend, 2 = optical flow
    int32_t packedA{0};
    int32_t packedB{0};
    int32_t _pad[2]{};
};
static_assert(sizeof(TemporalInterpolationPushConstants) == 32);

class TemporalInterpolator
{
public:
    TemporalInterpolator() = default;
    ~TemporalInterpolator();

    TemporalInterpolator(const TemporalInterpolator&) = delete;
    TemporalInterpolator& operator=(const TemporalInterpolator&) = delete;

    /// `allocator` enables the neural (RIFE) optical flow; without it, or
    /// without the model file, Optical Flow uses the block-matching shader.
    bool init(Device& device, VmaAllocator allocator = VK_NULL_HANDLE);
    void shutdown();

    [[nodiscard]] bool isInitialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool hasNeuralFlow() const noexcept { return m_rifeReady; }

    /// Largest network input, in pixels.  Bigger sources are analysed at a
    /// proportionally reduced size (the warp itself stays full resolution).
    static constexpr uint64_t kMaxNetworkPixels = 1920ull * 1088ull;
    /// The same limit for live playback and active scrubbing.  The full
    /// network costs 12-16 ms a frame on an RTX 4090, a whole 60 fps frame;
    /// paused frames, pre-renders and export use the full limit.
    static constexpr uint64_t kDraftNetworkPixels = 960ull * 544ull;
    static VkDeviceSize checkedArenaBytes(uint32_t width, uint32_t height,
                                          VkDeviceSize range, VkDeviceSize available);
    void beginSubmissionSlot(uint32_t slot);

    /// Record one interpolation dispatch.  `mode` uses TimeInterpolation's
    /// persisted numeric values (FrameBlending=1, OpticalFlow=2).
    bool render(VkCommandBuffer cmd,
                VkImageView outputView,
                const VkDescriptorImageInfo& sourceA,
                const VkDescriptorImageInfo& sourceB,
                uint32_t width, uint32_t height,
                float phase, int32_t mode,
                bool packedA, bool packedB,
                uint32_t submissionSlot,
                uint32_t layerIndex,
                uint64_t maxNetworkPixels = kMaxNetworkPixels);

    /// The model file, resolved against the app's assets folder.
    [[nodiscard]] static std::filesystem::path modelPath();

private:
    bool createDescriptorResources();
    bool createPipeline();

    // ── RIFE ─────────────────────────────────────────────────────────────
    struct RifeBlock {
        uint32_t cin{0};      // network input channels (15 or 20)
        uint32_t c{0};        // feature width
        uint32_t conv0aW{0}, conv0aB{0}, conv0bW{0}, conv0bB{0};
        std::array<uint32_t, 8> resW{}, resB{}, resBeta{};
        uint32_t lastW{0}, lastB{0};
    };
    struct Retired {
        Buffer   buffer;
        uint32_t slot{0};
    };

    bool initRife();
    bool createRifeDescriptors();
    bool createRifePipelines();
    bool loadRifeWeights();
    bool ensureArena(VkDeviceSize bytes);
    void retire(Buffer&& buffer);
    bool renderRife(VkCommandBuffer cmd, VkImageView outputView,
                    const VkDescriptorImageInfo& sourceA,
                    const VkDescriptorImageInfo& sourceB,
                    uint32_t width, uint32_t height, float phase,
                    bool packedA, bool packedB,
                    uint32_t submissionSlot, uint32_t layerIndex,
                    uint64_t maxNetworkPixels);
    VkShaderModule loadShaderModule(const char* fileName);

    Device* m_device{nullptr};
    PipelineManager m_pipelineManager;
    VkPipeline m_pipeline{VK_NULL_HANDLE};
    VkPipelineLayout m_pipelineLayout{VK_NULL_HANDLE};
    VkDescriptorPool m_descriptorPool{VK_NULL_HANDLE};
    VkDescriptorSetLayout m_descriptorSetLayout{VK_NULL_HANDLE};
    std::array<VkDescriptorSet,
               kTemporalMaxLayers * kTemporalSubmissionSlots> m_descriptorSets{};
    bool m_initialized{false};

    VmaAllocator m_allocator{VK_NULL_HANDLE};
    bool m_rifeReady{false};
    VkDescriptorPool m_rifePool{VK_NULL_HANDLE};
    VkDescriptorSetLayout m_rifeSetLayout{VK_NULL_HANDLE};
    VkPipelineLayout m_rifeLayout{VK_NULL_HANDLE};
    std::array<VkDescriptorSet,
               kTemporalMaxLayers * kTemporalSubmissionSlots> m_rifeSets{};
    VkPipeline m_pPrep{VK_NULL_HANDLE};
    VkPipeline m_pScene{VK_NULL_HANDLE};
    VkPipeline m_pConvStride2{VK_NULL_HANDLE};       // linear (encoder)
    VkPipeline m_pConvStride2Leaky{VK_NULL_HANDLE};  // IFBlock conv0
    VkPipeline m_pConvResidual{VK_NULL_HANDLE};      // ResConv
    VkPipeline m_pDeconvHalf{VK_NULL_HANDLE};        // encoder, 4 ch fp16
    VkPipeline m_pDeconvFloat{VK_NULL_HANDLE};       // lastconv, 24 ch fp32
    VkPipeline m_pPack{VK_NULL_HANDLE};
    VkPipeline m_pFlow{VK_NULL_HANDLE};
    VkPipeline m_pOut{VK_NULL_HANDLE};

    Buffer m_weights;
    Buffer m_weightsStaging;
    bool m_weightsUploadPending{false};
    uint32_t m_encConvW{0}, m_encConvB{0}, m_encDeconvW{0}, m_encDeconvB{0};
    std::array<RifeBlock, 4> m_blocks{};

    Buffer m_arena;
    std::vector<Retired> m_retired;
    uint32_t m_lastSlot{UINT32_MAX};
    VkDeviceSize m_maxStorageRange{0};
};

} // namespace rt
