#pragma once
/*
 * GpuPictureMemory.h — memory a software decoder writes its pictures to and
 * the graphics card reads them from.
 *
 * Decoding into ordinary memory means copying every picture into an upload
 * buffer afterwards: 66 MB per 4K ProRes 4444 frame, on one thread, about as
 * long as the decode itself takes. Here the decoder's buffers ARE upload
 * buffers. They stay mapped and get reused, because the first touch of fresh
 * memory costs as much as the copy did.
 *
 * Thread-safe. The pointers it lends out keep it alive; all of them, and it,
 * must be gone before GpuContext::shutdown().
 */

#include "decode/PictureMemory.h"
#include "vulkan/Buffer.h"

#include <chrono>
#include <map>
#include <mutex>
#include <vector>

#include <vulkan/vulkan_core.h>

namespace rt {

class GpuPictureMemory final : public PictureMemory,
                               public std::enable_shared_from_this<GpuPictureMemory>
{
public:
    /// `budgetBytes` = 0: PerformanceProfile::pictureMemoryBytes.
    explicit GpuPictureMemory(size_t budgetBytes = 0) noexcept : m_budget(budgetBytes) {}

    /// Null once the budget is used up, and while there is no working GPU.
    [[nodiscard]] std::shared_ptr<uint8_t> take(size_t bytes) noexcept override;

    struct Location
    {
        VkBuffer     buffer{VK_NULL_HANDLE};   ///< null = not in this memory
        VkDeviceSize offset{0};
    };
    /// Where the GPU finds `data`, a pointer into memory that is lent out. What
    /// the CPU has written to that memory is visible to the GPU afterwards.
    [[nodiscard]] Location find(const uint8_t* data) noexcept;

    /// Free the buffers nobody has used for `age`.
    void releaseIdle(std::chrono::steady_clock::duration age) noexcept;

    /// Bytes in buffers, lent out or idle.
    [[nodiscard]] size_t size() const noexcept;

private:
    struct Block
    {
        Buffer buffer;
        bool   lent{false};
        std::chrono::steady_clock::time_point returned{};
    };
    using Blocks = std::map<uintptr_t, Block>;   // by address
    /// Blocks on their way out. Freeing one takes milliseconds, so it happens
    /// where such a list goes out of scope, after the lock is released.
    using Retired = std::vector<Blocks::node_type>;

    void giveBack(const uint8_t* data) noexcept;
    Blocks::iterator newestIdle(size_t bytes);
    bool makeRoom(size_t bytes, Retired& retired);

    mutable std::mutex m_mutex;
    Blocks             m_blocks;
    size_t             m_total{0};     // includes blocks being created
    size_t             m_budget{0};
};

} // namespace rt
