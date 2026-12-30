/*
 * GpuPictureMemory.cpp — see GpuPictureMemory.h.
 */

#include <volk.h>
#include "playback/GpuPictureMemory.h"

#include "GpuContext.h"
#include "PerformanceProfile.h"
#include "vulkan/Allocator.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <exception>
#include <utility>

namespace rt {

std::shared_ptr<uint8_t> GpuPictureMemory::take(size_t bytes) noexcept
try {
    auto& gpu = GpuContext::get();
    if (bytes == 0 || !gpu.isInitialized() || !gpu.isOperational()) return nullptr;

    Retired retired;
    std::unique_lock lock(m_mutex);
    auto block = newestIdle(bytes);
    if (block == m_blocks.end()) {
        if (!makeRoom(bytes, retired)) return nullptr;
        m_total += bytes;
        lock.unlock();

        Block fresh;
        const bool usable =
            fresh.buffer.create(gpu.allocator().handle(), bytes, BufferUsage::StagingCached) &&
            fresh.buffer.isMapped() && fresh.buffer.isHostCached();

        lock.lock();
        if (!usable) {
            // Out of memory, or memory a decoder would crawl in. Make do with
            // what there is instead of trying again for every picture.
            m_total -= bytes;
            m_budget = std::max<size_t>(m_total, 1);
            spdlog::warn("GpuPictureMemory: no more GPU-readable memory; holding {} MB",
                         m_total >> 20);
            return nullptr;
        }
        const auto address = reinterpret_cast<uintptr_t>(fresh.buffer.map());
        block = m_blocks.emplace(address, std::move(fresh)).first;
        spdlog::debug("GpuPictureMemory: {} buffers, {} MB", m_blocks.size(), m_total >> 20);
    }
    block->second.lent = true;
    auto* const data = reinterpret_cast<uint8_t*>(block->first);
    lock.unlock();   // giveBack() locks it, also when the next line throws
    return {data, [self = shared_from_this()](const uint8_t* p) { self->giveBack(p); }};
} catch (const std::exception&) {
    return nullptr;
}

void GpuPictureMemory::giveBack(const uint8_t* data) noexcept
{
    std::lock_guard lock(m_mutex);
    const auto block = m_blocks.find(reinterpret_cast<uintptr_t>(data));
    if (block == m_blocks.end()) return;
    block->second.lent     = false;
    block->second.returned = std::chrono::steady_clock::now();
}

GpuPictureMemory::Location GpuPictureMemory::find(const uint8_t* data) noexcept
{
    const auto address = reinterpret_cast<uintptr_t>(data);
    std::lock_guard lock(m_mutex);
    auto block = m_blocks.upper_bound(address);
    if (block == m_blocks.begin()) return {};
    --block;
    const VkDeviceSize offset = address - block->first;
    if (offset >= block->second.buffer.size()) return {};
    block->second.buffer.flush();   // does nothing on coherent memory, the usual kind
    return {block->second.buffer.handle(), offset};
}

void GpuPictureMemory::releaseIdle(std::chrono::steady_clock::duration age) noexcept
try {
    const auto cutoff = std::chrono::steady_clock::now() - age;
    Retired retired;
    std::lock_guard lock(m_mutex);
    for (auto it = m_blocks.begin(); it != m_blocks.end();) {
        const auto block = it++;
        if (block->second.lent || block->second.returned > cutoff) continue;
        m_total -= block->second.buffer.size();
        retired.push_back(m_blocks.extract(block));
    }
} catch (const std::exception&) {
}

size_t GpuPictureMemory::size() const noexcept
{
    std::lock_guard lock(m_mutex);
    return m_total;
}

/// The idle block of exactly this size that came back last: the likeliest to
/// be in the CPU's caches still. With the lock held.
GpuPictureMemory::Blocks::iterator GpuPictureMemory::newestIdle(size_t bytes)
{
    auto newest = m_blocks.end();
    for (auto it = m_blocks.begin(); it != m_blocks.end(); ++it) {
        const Block& block = it->second;
        if (block.lent || block.buffer.size() != bytes) continue;
        if (newest == m_blocks.end() || block.returned > newest->second.returned) newest = it;
    }
    return newest;
}

/// Retire idle blocks, oldest first, until `bytes` more fit. With the lock held.
bool GpuPictureMemory::makeRoom(size_t bytes, Retired& retired)
{
    const size_t budget = m_budget != 0 ? m_budget : perfProfile().pictureMemoryBytes;
    while (m_total + bytes > budget) {
        auto oldest = m_blocks.end();
        for (auto it = m_blocks.begin(); it != m_blocks.end(); ++it) {
            if (it->second.lent) continue;
            if (oldest == m_blocks.end() || it->second.returned < oldest->second.returned)
                oldest = it;
        }
        if (oldest == m_blocks.end()) return false;
        m_total -= oldest->second.buffer.size();
        retired.push_back(m_blocks.extract(oldest));
    }
    return true;
}

} // namespace rt
