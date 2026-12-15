/*
 * CudaVulkanInterop — Zero-copy frame sharing between CUDA and Vulkan.
 *
 * Uses VK_KHR_external_memory_win32 to export Vulkan device memory as
 * a Win32 HANDLE, then import into CUDA via cuImportExternalMemory.
 * This lets NVDEC output be read directly by Vulkan compute shaders
 * (NV12→BGRA) without any CPU-side PCIe transfer.
 *
 * Requires ROUNDTABLE_HAS_CUDA. Without it, frames go through the
 * CPU upload path.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace rt {

// Forward declarations
class CudaContext;

/// Represents a shared CUDA↔Vulkan memory allocation (linear buffer).
/// Contains raw handles — use move semantics for ownership transfer.
struct SharedAllocation
{
    void*    cudaDevicePtr{nullptr};  // CUdeviceptr (linear GPU buffer)
    void*    vulkanBuffer{nullptr};   // VkBuffer
    void*    vulkanMemory{nullptr};   // VkDeviceMemory (exportable)
    void*    cudaExtMemory{nullptr};  // CUexternalMemory
    void*    winHandle{nullptr};      // HANDLE (Win32 for export)
    uint32_t width{0};
    uint32_t height{0};
    size_t   sizeBytes{0};           // Total buffer size — NV12 = W*H*3/2,
                                     // P010 = W*H*3 (samples are 2 bytes)
    size_t   allocSize{0};           // Actual VkDeviceMemory allocation size
    bool     tenBit{false};          // true = P010/P016 (16-bit samples,
                                     // upper 10-bit data); false = NV12 8-bit.
                                     // Pool matching keys on this so an
                                     // 8-bit alloc never gets handed out to
                                     // a P010 caller (or vice versa).
    bool     valid{false};

    SharedAllocation() = default;

    // Move semantics — ownership transfer for pooled allocations
    SharedAllocation(SharedAllocation&& other) noexcept = default;
    SharedAllocation& operator=(SharedAllocation&& other) noexcept = default;

    // Prevent accidental copies (raw pointers would be shallow-copied)
    SharedAllocation(const SharedAllocation&) = delete;
    SharedAllocation& operator=(const SharedAllocation&) = delete;
};

class CudaVulkanInterop
{
public:
    explicit CudaVulkanInterop(CudaContext& cuda);
    ~CudaVulkanInterop();

    // Non-copyable
    CudaVulkanInterop(const CudaVulkanInterop&) = delete;
    CudaVulkanInterop& operator=(const CudaVulkanInterop&) = delete;

    /// Initialize interop — requires Vulkan device with external memory extensions.
    bool init(void* vkDevice, void* vkPhysicalDevice);

    /// Shut down and free all shared allocations.
    void shutdown();

    /// Check if interop is available and initialized.
    [[nodiscard]] bool isAvailable() const noexcept { return m_available; }

    /// Acquire a shared NV12 / P010 buffer accessible from both CUDA and
    /// Vulkan.  Prefers returning a pooled allocation with matching
    /// dimensions AND bit-depth.
    /// Size: NV12 = W*H*3/2 bytes, P010 = W*H*3 bytes.
    [[nodiscard]] std::unique_ptr<SharedAllocation> allocate(
        uint32_t width, uint32_t height, bool tenBit = false);

    /// Release a shared allocation back to the pool (or destroy if pool is full).
    void free(std::unique_ptr<SharedAllocation> alloc);

    /// Copy NV12 planes from CUDA device memory to the shared Vulkan buffer.
    /// srcY/srcUV are raw CUDA device pointers (CUdeviceptr cast to void*).
    /// This is a GPU→GPU copy — no PCIe transfer involved.
    /// The shared buffer layout: Y plane at offset 0 (W×H bytes),
    ///   UV plane at offset W*H (W*H/2 bytes).
    /// Signals an external timeline semaphore when done (no CPU stall).
    /// Use vkSemaphore() / lastSignalValue() to pass to Vulkan wait.
    bool copyNv12FromCuda(SharedAllocation& alloc,
                          const void* srcY, int yPitch,
                          const void* srcUV, int uvPitch,
                          uint32_t width, uint32_t height);

    /// Copy P010 / P016 planes from CUDA device memory to the shared
    /// Vulkan buffer.  Identical contract to copyNv12FromCuda, but each
    /// sample is 2 bytes (16-bit word, upper 10 or all 16 bits valid).
    /// The shared buffer layout matches NV12's plane order but at 2× the
    /// byte count per sample:
    ///   Y plane:  offset 0,            W*H*2 bytes, tight pitch = W*2.
    ///   UV plane: offset W*H*2,        W*H bytes,   tight pitch = W*2.
    /// The alloc MUST have been obtained via allocate(w,h,/*tenBit=*/true).
    bool copyP010FromCuda(SharedAllocation& alloc,
                          const void* srcY, int yPitch,
                          const void* srcUV, int uvPitch,
                          uint32_t width, uint32_t height);

    /// The Vulkan timeline semaphore signaled after each CUDA copy.
    /// Pass this to vkQueueSubmit waitSemaphores so Vulkan waits for CUDA.
    [[nodiscard]] void* vkSemaphore() const noexcept { return m_vkSemaphore; }

    /// The timeline value most recently signaled by CUDA.
    /// Lock-free atomic load — safe to call concurrently with
    /// copyNv12FromCuda from a different worker thread.  The returned
    /// value may have been advanced past the caller's own signal by an
    /// interleaving worker; that's harmless because Vulkan timeline-
    /// semaphore waits succeed when the timeline reaches OR exceeds
    /// the wait value, and stream FIFO guarantees the caller's
    /// preceding signal is already processed by the time a later
    /// signal lands.
    [[nodiscard]] uint64_t lastSignalValue() const noexcept {
        return m_semaphoreValue.load(std::memory_order_acquire);
    }

    /// Diagnostic snapshot of the allocator's CPU-side bookkeeping.
    /// `live` is the count of SharedAllocations currently checked out
    /// to callers (allocate() succeeded, free() not yet returned).
    /// `pooled` is the count sitting idle in the recycle pool waiting
    /// to be reused.  Sustained growth in `live` across consecutive
    /// snapshots while playback is steady-state is the canonical
    /// leak signature.
    struct Stats {
        size_t live{0};
        size_t pooled{0};
    };
    [[nodiscard]] Stats stats() const;

private:
    CudaContext& m_cuda;
    bool         m_available{false};
    void*        m_vkDevice{nullptr};
    void*        m_vkPhysicalDevice{nullptr};

    // Vulkan function pointer (loaded via vkGetDeviceProcAddr)
    void*        m_pfnGetMemoryWin32Handle{nullptr};
    void*        m_pfnGetSemaphoreWin32Handle{nullptr};

    // Device-local memory type index compatible with external export
    uint32_t     m_memoryTypeIndex{UINT32_MAX};

    // Cached memory properties (queried once in init(), reused in allocations)
    void*        m_memPropsRaw{nullptr};  // VkPhysicalDeviceMemoryProperties

    // ── CUDA↔Vulkan timeline semaphore ───────────────────────────────
    void*        m_vkSemaphore{nullptr};         // VkSemaphore (timeline)
    void*        m_cudaExternalSemaphore{nullptr}; // CUexternalSemaphore
    void*        m_semaphoreWinHandle{nullptr};  // HANDLE (Win32)
    // Monotonically increasing. Stored as atomic so lastSignalValue()
    // can be a lock-free read. The increment + signal pair inside
    // copyNv12FromCuda still runs under m_mutex to preserve monotonic
    // ordering across concurrent workers.
    std::atomic<uint64_t> m_semaphoreValue{0};

    // Track live allocations for cleanup
    std::vector<SharedAllocation*> m_liveAllocations;

    // ── Allocation pool (reuse instead of alloc/free per frame) ──────
    std::vector<std::unique_ptr<SharedAllocation>> m_pool;
    size_t m_poolCapacity{4};

    // ── Shared-state mutex ───────────────────────────────────────────
    //
    // Guards every mutation of m_pool, m_liveAllocations, and
    // m_semaphoreValue, plus the cuSignalExternalSemaphoresAsync call
    // that pairs with the semaphore increment.  Before this lock
    // existed, the prefetch worker pool's two concurrent NVDEC threads
    // raced on these structures the moment a multi-clip project
    // activated a second worker, producing the symptom in
    // logs/perf_log.txt where ZC fell from 100% to 0% within ~2 s of
    // the second NVDEC session starting and never recovered (the pool
    // ended up holding moved-from unique_ptrs, every subsequent
    // interop->allocate returned a null SharedAllocation, and
    // convertDecodedToCacheGpu silently fell back to the legacy
    // transferHardwareFrame CPU-bounce path for the rest of the
    // session).
    //
    // The lock is held only across the CPU-side bookkeeping + the
    // CUDA driver calls (cuMemcpy2D on the default stream, the signal
    // call).  CUDA does its actual data movement asynchronously on the
    // GPU, so wall-clock parallelism between workers is preserved —
    // the lock is contested only for the brief command-record window.
    mutable std::mutex m_mutex;

    /// Actually create a new shared allocation (bypasses pool).
    [[nodiscard]] std::unique_ptr<SharedAllocation> allocateNew(
        uint32_t width, uint32_t height, bool tenBit = false);

    /// Actually destroy a shared allocation (bypasses pool).
    void freeImmediate(std::unique_ptr<SharedAllocation> alloc);

    // ── Allocation helpers (break down allocateNew) ──────────────────
    [[nodiscard]] bool createVulkanBuffer(SharedAllocation& alloc, void* vkDevice);
    [[nodiscard]] uint32_t findCompatibleMemoryType(SharedAllocation& alloc, void* vkDevice,
                                                     void* vkPhysicalDevice);
    [[nodiscard]] bool allocateAndBindMemory(SharedAllocation& alloc, void* vkDevice,
                                              uint32_t memTypeIdx);
    [[nodiscard]] bool exportWin32Handle(SharedAllocation& alloc, void* vkDevice);
    /// Import Vulkan memory into CUDA via cuImportExternalMemory.
    /// CUDA-only — does not require VkDevice.
    [[nodiscard]] bool importIntoCuda(SharedAllocation& alloc);

    // ── Semaphore helpers ────────────────────────────────────────────
    bool createTimelineSemaphore(void* vkDevice);
    void destroyTimelineSemaphore();
};

} // namespace rt
