/*
 * MediaPoolPrefetchGpu.h — Vulkan-aware helpers for the GPU-resident
 * prefetch decode path.
 *
 * Kept in its own header so the broader prefetch translation units
 * (MediaPoolPrefetchSchedule.cpp, MediaPoolPrefetchDecode.cpp, etc.)
 * are not forced to pull in Vulkan headers — only the two TUs that
 * actually touch GPU state (MediaPoolPrefetchSchedule.cpp for per-worker
 * lifecycle, MediaPoolPrefetchConvertGpu.cpp for the convert + copy
 * pipeline) include this.
 */

#pragma once

#include "vulkan/CommandPool.h"
#include "GpuGenerationCache.h"
#include "playback/GpuPictureMemory.h"

#include <vulkan/vulkan_core.h>
#include <deque>
#include <memory>

namespace rt {

class Nv12Converter;
class Texture;
class CudaVulkanInterop;
struct SharedAllocation;

// Forward decls so the helper signature compiles without including
// MediaPool.h here.
class  MediaPool;
struct PrefetchDecoderState;
struct PrefetchTask;
struct DecodedFrame;
struct CachedFrame;

/// Per-prefetch-worker Vulkan resources.  Allocated on the worker stack
/// in MediaPool::prefetchWorker; destroyed when the worker exits.
///
/// cmdPool: spec-correct per-worker VkCommandPool, addresses the May
///   driver teardown crash.
/// device: the device the pending fences belong to (set with cmdPool).
struct WorkerGpuState {
    rt::CommandPool cmdPool;
    VkDevice        device{VK_NULL_HANDLE};

    /// Per-worker Nv12Converter (per-worker
    /// descriptor sets refactor, 2026-05-22).  Each prefetch worker
    /// gets its OWN converter instance so the input planar textures,
    /// output texture, and descriptor sets are not shared across
    /// workers — removing the apiMutex bottleneck and the inline
    /// vkWaitForFences that was serialising all workers through a
    /// single shared converter.  Lazy-created the first time the
    /// worker takes the GPU-resident decode path (so a worker that
    /// only ever sees CPU-fallback frames never allocates one).
    // One per source/destination size, so that a worker going back and forth
    // between two files doesn't recreate its textures each time.
    GpuGenerationCache<Nv12Converter> nv12Converters{
        {6, 256ull * 1024ull * 1024ull}};

    /// Deferred-cleanup ring. Each entry holds the per-submission
    /// resources that can only be freed once the GPU has finished
    /// executing the submission. pollAndCleanup() walks the deque in
    /// submit-order; the destructor drains anything still in flight.
    ///
    /// Prefetch submits on the compute queue while the compositor submits on
    /// the graphics queue. Each CachedFrame carries the producer timeline
    /// semaphore/value, and the compositor waits for that value in its own
    /// submission. The fence here therefore governs CPU-side resource
    /// lifetime only; it is not an inline cross-queue visibility wait.
    ///
    /// sharedAlloc (when set) is returned to its interop pool on
    /// cleanup — the zero-copy CUDA buffer can't be released until the
    /// GPU has finished reading from it.
    struct PendingSubmit {
        VkFence                              fence{VK_NULL_HANDLE};
        VkCommandBuffer                      cmdBuf{VK_NULL_HANDLE};
        std::unique_ptr<SharedAllocation>    sharedAlloc;
        CudaVulkanInterop*                   interop{nullptr};
        // The decoded picture the GPU reads straight from GpuPictureMemory;
        // the decoder would write its next one there otherwise.
        std::shared_ptr<void>                pictureHold;
        // Holds a ref to the per-frame dst Texture so it isn't returned
        // to PrefetchTexturePool by the CachedFrame's gpuTextureOwner
        // deleter before the GPU has finished writing to it.  Without
        // this, fast FrameCache eviction (within the few ms before the
        // fence signals) could drop the texture's refcount to 0 and
        // free its VkImage while the convert+copy is still pending.
        std::shared_ptr<Texture>             dstHold;
        std::shared_ptr<Nv12Converter>       converterHold;
    };
    std::deque<PendingSubmit> pending;

    // Constructor + destructor defined out-of-line in
    // MediaPoolPrefetchConvertGpu.cpp so the complete type of
    // Nv12Converter (held by unique_ptr above) is in scope when the
    // implicit member destructors are generated.
    WorkerGpuState();
    ~WorkerGpuState();

    WorkerGpuState(const WorkerGpuState&) = delete;
    WorkerGpuState& operator=(const WorkerGpuState&) = delete;

    /// True when the command pool is valid — i.e. the worker can take
    /// the GPU-resident decode path.
    [[nodiscard]] bool ready() const noexcept {
        return cmdPool.handle() != VK_NULL_HANDLE;
    }

    /// Non-blocking sweep: free resources for any pending submission
    /// whose fence has signalled. Prefetch workers do this every round,
    /// so that an idle one doesn't keep a picture. O(N) in completed
    /// entries only; stops at the first not-yet-signalled fence (submit
    /// order = signal order).
    void pollAndCleanup();

    /// Free what one submission held on to. The GPU must be done with it, or
    /// it was never submitted.
    void release(PendingSubmit& submit);

    /// Blocking: wait for every pending submission and free its resources.
    /// The export decoder calls this before handing a GPU-converted frame
    /// on, so nothing downstream can see the texture before it is written.
    void waitForPending();

    /// Lazy-create or reuse a source/destination-specific converter generation.
    std::shared_ptr<Nv12Converter> ensureNv12Converter(
        uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH);

};

/// Dispatch helper: wraps the eligibility checks (PR-4 feature flag,
/// wgs validity) around MediaPool::convertDecodedToCacheGpu so callers in
/// translation units that include this header do not need to depend on
/// CompositeService.h or on the WorkerGpuState methods directly.
///
/// Returns nullptr on any ineligibility OR on GPU-path failure;
/// callers must fall back to the CPU convertDecodedToCache path.
/// Create the command pool and semaphore a WorkerGpuState needs, once the
/// GpuContext is up. Safe to call repeatedly; true when `wgs.ready()`.
/// `who` names the owner in the warning logged on failure.
bool initWorkerGpuState(WorkerGpuState& wgs, const char* who);

std::shared_ptr<CachedFrame> tryConvertDecodedToCacheGpu(
    MediaPool&            pool,
    PrefetchDecoderState& state,
    const PrefetchTask&   task,
    DecodedFrame&         decoded,
    int64_t               frameNumber,
    WorkerGpuState*       wgs);

} // namespace rt
