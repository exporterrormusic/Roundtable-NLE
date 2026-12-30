/*
 * CommandPool.cpp — Per-thread command buffer management.
 * Step 2: Vulkan Initialization
 */

#include <volk.h>
#include "vulkan/CommandPool.h"
#include "vulkan/Device.h"
#include "GpuContext.h"
#include "GpuScheduler.h"

#include <spdlog/spdlog.h>
#include <algorithm>
#include <utility>

namespace rt {

// ── kindForQueue ────────────────────────────────────────────────────────────
//
// Resolve a raw VkQueue handle back to the GpuQueueKind the scheduler
// uses for routing.  CommandPool's submit-one-shot helpers take a raw
// VkQueue from callers (legacy API); the scheduler wants a kind.  Look
// up the handle in GpuContext to figure out which queue family it is.
//
// Falls back to Graphics if the queue isn't recognized (shouldn't
// normally happen — every queue handle in this codebase comes from
// Device, and Device exposes graphics/compute/transfer).
static GpuQueueKind kindForQueue(VkQueue queue) noexcept
{
    if (queue == VK_NULL_HANDLE) return GpuQueueKind::Graphics;
    auto& gpu = GpuContext::get();
    if (!gpu.scheduler().isInitialized()) return GpuQueueKind::Graphics;
    if (queue == gpu.computeQueue())              return GpuQueueKind::Compute;
    if (queue == gpu.device().transferQueue())    return GpuQueueKind::Transfer;
    // Graphics is the most common case + the safe fallback.
    return GpuQueueKind::Graphics;
}

// ── Destructor ──────────────────────────────────────────────────────────────

CommandPool::~CommandPool()
{
    destroy();
}

// ── Move constructor ────────────────────────────────────────────────────────

CommandPool::CommandPool(CommandPool&& other) noexcept
    : m_device(other.m_device)
    , m_pool(other.m_pool)
    , m_queueMutex(other.m_queueMutex)
{
    other.m_device     = VK_NULL_HANDLE;
    other.m_pool       = VK_NULL_HANDLE;
    other.m_queueMutex = nullptr;
}

// ── Move assignment ─────────────────────────────────────────────────────────

CommandPool& CommandPool::operator=(CommandPool&& other) noexcept
{
    if (this != &other)
    {
        destroy();
        m_device       = other.m_device;
        m_pool         = other.m_pool;
        m_queueMutex   = other.m_queueMutex;
        other.m_device     = VK_NULL_HANDLE;
        other.m_pool       = VK_NULL_HANDLE;
        other.m_queueMutex = nullptr;
    }
    return *this;
}

// ── create ──────────────────────────────────────────────────────────────────

bool CommandPool::create(VkDevice device, uint32_t queueFamilyIndex,
                         VkCommandPoolCreateFlags flags)
{
    m_device = device;

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = queueFamilyIndex;
    poolInfo.flags            = flags;

    VkResult result = vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_pool);
    if (result != VK_SUCCESS)
    {
        spdlog::error("Failed to create command pool (VkResult: {})", static_cast<int>(result));
        return false;
    }

    return true;
}

// ── destroy ─────────────────────────────────────────────────────────────────

void CommandPool::destroy()
{
    if (m_pool != VK_NULL_HANDLE && m_device != VK_NULL_HANDLE)
    {
        vkDestroyCommandPool(m_device, m_pool, nullptr);
        m_pool = VK_NULL_HANDLE;
    }
    m_device = VK_NULL_HANDLE;
}

// ── allocateBuffer ──────────────────────────────────────────────────────────

VkCommandBuffer CommandPool::allocateBuffer()
{
    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool        = m_pool;
    allocInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;

    VkCommandBuffer buffer;
    VkResult result = vkAllocateCommandBuffers(m_device, &allocInfo, &buffer);
    if (result != VK_SUCCESS)
    {
        spdlog::error("Failed to allocate command buffer");
        return VK_NULL_HANDLE;
    }

    return buffer;
}

// ── freeBuffer ──────────────────────────────────────────────────────────────

void CommandPool::freeBuffer(VkCommandBuffer buffer)
{
    if (buffer != VK_NULL_HANDLE)
        vkFreeCommandBuffers(m_device, m_pool, 1, &buffer);
}

// ── reset ───────────────────────────────────────────────────────────────────

void CommandPool::reset(VkCommandPoolResetFlags flags)
{
    vkResetCommandPool(m_device, m_pool, flags);
}

// ── beginSingleTime ─────────────────────────────────────────────────────────

VkCommandBuffer CommandPool::beginSingleTime()
{
    VkCommandBuffer buffer = allocateBuffer();
    if (buffer == VK_NULL_HANDLE) return VK_NULL_HANDLE;

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    if (vkBeginCommandBuffer(buffer, &beginInfo) != VK_SUCCESS) {
        freeBuffer(buffer);
        return VK_NULL_HANDLE;
    }
    return buffer;
}

// ── Helper: submit, wait on fence, destroy fence, free buffer ────────────────

/// Submit a command buffer through GpuScheduler, wait for completion,
/// then destroy the fence.
///
/// P1 of CLAUDE_IMPROVEMENT_PLAN: this used to call vkQueueSubmit
/// directly with an optional mutex guard.  Now it routes through
/// GpuContext::scheduler().  The `mtx` parameter is preserved for
/// backwards compatibility (callers may still pass it) but ignored:
/// the scheduler owns queue mutex ordering globally.
static bool submitAndWait(VkDevice device, VkQueue queue,
                           VkCommandBuffer buffer, VkSubmitInfo& submitInfo,
                           std::mutex* /*mtx*/)
{
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    if (vkCreateFence(device, &fenceInfo, nullptr, &fence) != VK_SUCCESS) {
        spdlog::error("CommandPool: could not create a one-shot fence");
        return false;
    }

    GpuSubmission sub{};
    sub.cmd                  = buffer;
    sub.queue                = kindForQueue(queue);
    sub.pNext                = submitInfo.pNext;
    sub.waitSemaphores       = submitInfo.pWaitSemaphores;
    sub.waitStages           = submitInfo.pWaitDstStageMask;
    sub.waitSemaphoreCount   = submitInfo.waitSemaphoreCount;
    sub.signalSemaphores     = submitInfo.pSignalSemaphores;
    sub.signalSemaphoreCount = submitInfo.signalSemaphoreCount;
    sub.completionFence      = fence;
    sub.tag                  = "CommandPool::submitAndWait";

    // A failed submission leaves the fence unsignaled forever. A successful
    // one must finish before the caller can release its temporary resources.
    VkResult status = GpuContext::get().scheduler().submit(sub);
    if (status == VK_SUCCESS) {
        status = vkWaitForFences(device, 1, &fence, VK_TRUE, 1'500'000'000ull);
        if (status == VK_TIMEOUT) {
            spdlog::warn("CommandPool: one-shot GPU work still pending after 1500 ms");
            status = vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
        }
    }
    if (status != VK_SUCCESS) {
        spdlog::error("CommandPool: one-shot GPU work failed ({})", static_cast<int>(status));
        if (status == VK_ERROR_DEVICE_LOST) GpuContext::get().signalDeviceLost();
    }
    vkDestroyFence(device, fence, nullptr);
    return status == VK_SUCCESS;
}

// ── endSingleTime ───────────────────────────────────────────────────────────

bool CommandPool::endSingleTime(VkCommandBuffer buffer, VkQueue queue,
                                 std::mutex* queueMutex)
{
    if (!buffer) return false;
    if (vkEndCommandBuffer(buffer) != VK_SUCCESS) {
        freeBuffer(buffer);
        return false;
    }

    VkSubmitInfo submitInfo{};
    submitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers    = &buffer;

    std::mutex* mtx = queueMutex ? queueMutex : m_queueMutex;
    const bool completed = submitAndWait(m_device, queue, buffer, submitInfo, mtx);
    freeBuffer(buffer);
    return completed;
}

} // namespace rt

