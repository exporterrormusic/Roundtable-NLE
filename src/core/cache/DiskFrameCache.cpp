/*
 * DiskFrameCache.cpp — persistent disk-backed frame cache implementation
 */

#include "DiskFrameCache.h"
#include "PathUtils.h"
#include "PerformanceProfile.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <spdlog/spdlog.h>

namespace rt {

namespace {

/// FNV-1a 64-bit hash
uint64_t fnv1a(const void* data, size_t len)
{
    auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::string toHex(uint64_t v)
{
    char buf[17];
    snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

} // namespace

// ─── Construction ───────────────────────────────────────────────────────────

DiskFrameCache::DiskFrameCache(const std::filesystem::path& cacheDir,
                               size_t budgetBytes)
    : m_cacheDir(cacheDir)
    , m_budget(budgetBytes)
{
    std::error_code ec;
    std::filesystem::create_directories(m_cacheDir, ec);

    scanExistingCache();

    m_writer.start("DiskFrameCache writer",
                   [this](std::stop_token stop) { writerThread(stop); });

    spdlog::info("DiskFrameCache: dir='{}', budget={:.1f} GB, existing={} entries ({:.1f} MB)",
                 pathToUtf8(m_cacheDir),
                 m_budget.load() / (1024.0 * 1024.0 * 1024.0),
                 m_entryCount.load(),
                 m_diskUsed.load() / (1024.0 * 1024.0));
}

DiskFrameCache::~DiskFrameCache()
{
    // Before any member goes. A stop_token wait cannot miss the stop.
    m_writer.stop();
}

// ─── Media registration ─────────────────────────────────────────────────────

void DiskFrameCache::registerMedia(uint64_t mediaId,
                                   const std::filesystem::path& filePath)
{
    auto hash = computePathHash(filePath);
    std::lock_guard lock(m_mutex);
    m_mediaToHash[mediaId] = {std::move(hash), ++m_revision};
}

void DiskFrameCache::unregisterMedia(uint64_t mediaId)
{
    std::lock_guard lock(m_mutex);
    m_mediaToHash.erase(mediaId);
}

// ─── Persistent key computation ─────────────────────────────────────────────

std::string DiskFrameCache::computePathHash(const std::filesystem::path& filePath) const
{
    std::error_code ec;
    auto canonical = std::filesystem::canonical(filePath, ec);
    std::string pathStr = ec ? pathToUtf8(filePath) : pathToUtf8(canonical);

    auto fileSize = std::filesystem::file_size(filePath, ec);
    auto mtime    = std::filesystem::last_write_time(filePath, ec);
    auto mtimeVal = mtime.time_since_epoch().count();

    // Combine: path + size + mtime via FNV-1a with bit mixing
    uint64_t h = fnv1a(pathStr.data(), pathStr.size());
    h ^= fnv1a(&fileSize, sizeof(fileSize)) + 0x9e3779b9 + (h << 6) + (h >> 2);
    h ^= fnv1a(&mtimeVal, sizeof(mtimeVal)) + 0x9e3779b9 + (h << 6) + (h >> 2);

    return toHex(h);
}

std::filesystem::path DiskFrameCache::framePath(const std::string& hash,
                                                int64_t frameNumber,
                                                ResolutionTier tier) const
{
    // Layout: <cacheDir>/frames/<hash>/<frameNumber>_<tier>.bin
    char name[64];
    snprintf(name, sizeof(name), "%lld_%d.bin",
             static_cast<long long>(frameNumber),
             static_cast<int>(tier));
    return m_cacheDir / "frames" / hash / name;
}

// ─── Read ───────────────────────────────────────────────────────────────────

std::shared_ptr<CachedFrame> DiskFrameCache::get(
    uint64_t mediaId, int64_t frameNumber, ResolutionTier tier)
{
    std::unique_lock lock(m_mutex);
    auto reg = m_mediaToHash.find(mediaId);
    if (reg == m_mediaToHash.end()) return {};
    const DiskKey key{reg->second.hash, frameNumber, static_cast<uint8_t>(tier)};
    if (!m_diskIndex.contains(key)) return {};
    const auto revision = reg->second.revision;
    const auto path = framePath(key.pathHash, frameNumber, tier);
    lock.unlock();
    auto frame = readFrame(path, mediaId, tier);
    lock.lock();
    reg = m_mediaToHash.find(mediaId);
    if (reg == m_mediaToHash.end() || reg->second.revision != revision
        || !m_diskIndex.contains(key)) return {};
    if (!frame) {
        m_diskIndex.invalidate(key);
        updateStatsLocked();
        return {};
    }
    frame->frameNumber = frameNumber;
    return frame;
}

bool DiskFrameCache::contains(uint64_t mediaId, int64_t frameNumber,
                              ResolutionTier tier) const
{
    std::lock_guard lock(m_mutex);
    auto reg = m_mediaToHash.find(mediaId);
    return reg != m_mediaToHash.end() && m_diskIndex.contains(
        {reg->second.hash, frameNumber, static_cast<uint8_t>(tier)});
}

void DiskFrameCache::putAsync(std::shared_ptr<CachedFrame> frame)
{
    // Do not trigger readback of a GPU-only surface for a speculative write.
    if (!frame || !frame_disk::validLayout(frame->width, frame->height, frame->stride,
                                            frame->pixels.size())) return;
    const auto bytes = frame->pixels.size();
    std::lock_guard lock(m_mutex);
    auto reg = m_mediaToHash.find(frame->mediaId);
    if (reg == m_mediaToHash.end() || bytes > m_budget.load()) return;
    DiskKey key{reg->second.hash, frame->frameNumber, static_cast<uint8_t>(frame->tier)};
    if (m_diskIndex.contains(key)) return;
    for (const auto& job : m_writeQueue)
        if (job.key == key && job.revision == reg->second.revision) return;

    const auto cap = std::max(kMinWriteQueue, perfProfile().diskWriteQueueDepth);
    while (m_writeQueue.size() >= cap || m_queuedBytes + bytes > frame_disk::maxQueueBytes) {
        m_queuedBytes -= m_writeQueue.front().frame->pixels.size();
        m_writeQueue.pop_front();
    }
    m_queuedBytes += bytes;
    m_writeQueue.push_back({std::move(key), reg->second.revision, std::move(frame)});
    m_writerCv.notify_one();
}

void DiskFrameCache::writerThread(std::stop_token stop)
{
    while (!stop.stop_requested()) {
        std::unique_lock lock(m_mutex);
        m_writerCv.wait(lock, stop, [this] { return !m_writeQueue.empty(); });
        if (stop.stop_requested()) return;
        auto job = std::move(m_writeQueue.front());
        m_writeQueue.pop_front();
        m_queuedBytes -= job.frame->pixels.size();
        const auto current = [&] {
            auto reg = m_mediaToHash.find(job.frame->mediaId);
            return reg != m_mediaToHash.end() && reg->second.revision == job.revision
                && !m_diskIndex.contains(job.key);
        };
        if (!current()) continue;
        const auto path = framePath(job.key.pathHash, job.key.frameNumber, job.frame->tier);
        lock.unlock();

        std::error_code ec;
        const auto dir = path.parent_path();
        std::filesystem::create_directories(dir, ec);
        if (ec || std::filesystem::is_symlink(dir, ec) || ec
            || std::filesystem::is_symlink(dir.parent_path(), ec) || ec) continue;
        frame_disk::StagedFrame staged(path);
        if (!writeFrame(staged.path(), *job.frame)) continue;
        const auto bytes = std::filesystem::file_size(staged.path(), ec);
        if (ec || stop.stop_requested()) continue;

        std::lock_guard maintenance(m_maintenance);
        lock.lock();
        if (!current()) continue;
        lock.unlock();
        if (!staged.commit(path)) continue;
        lock.lock();
        m_diskIndex.insert(job.key, static_cast<size_t>(bytes));
        updateStatsLocked();
        lock.unlock();
        enforceBudget();
    }
}

bool DiskFrameCache::writeFrame(const std::filesystem::path& path,
                                const CachedFrame& frame) const
{
    std::ofstream file(path, std::ios::binary);
    if (!file) return false;

    file.write(reinterpret_cast<const char*>(&kMagic), 4);
    file.write(reinterpret_cast<const char*>(&kVersion), 4);
    file.write(reinterpret_cast<const char*>(&frame.width), 4);
    file.write(reinterpret_cast<const char*>(&frame.height), 4);
    file.write(reinterpret_cast<const char*>(&frame.stride), 4);

    auto tierVal = static_cast<uint8_t>(frame.tier);
    file.write(reinterpret_cast<const char*>(&tierVal), 1);

    uint8_t flags = 0;
    if (frame.unpackedAlpha)      flags |= 0x01;
    if (frame.premultipliedAlpha) flags |= 0x02;
    if (frame.isKeyframe)         flags |= 0x04;
    file.write(reinterpret_cast<const char*>(&flags), 1);

    file.write(reinterpret_cast<const char*>(&frame.timestamp), 8);

    auto pixelSize = static_cast<uint64_t>(frame.pixels.size());
    file.write(reinterpret_cast<const char*>(&pixelSize), 8);
    file.write(reinterpret_cast<const char*>(frame.pixels.data()),
               static_cast<std::streamsize>(pixelSize));

    file.close();
    return file.good();
}

std::shared_ptr<CachedFrame> DiskFrameCache::readFrame(
    const std::filesystem::path& path, uint64_t mediaId, ResolutionTier tier) const
{
    std::ifstream file(path, std::ios::binary);
    if (!file) return nullptr;

    uint32_t magic{}, version{};
    file.read(reinterpret_cast<char*>(&magic), 4);
    file.read(reinterpret_cast<char*>(&version), 4);

    if (magic != kMagic || version != kVersion)
        return nullptr;

    auto frame = std::make_shared<CachedFrame>();
    frame->mediaId = mediaId;

    file.read(reinterpret_cast<char*>(&frame->width), 4);
    file.read(reinterpret_cast<char*>(&frame->height), 4);
    file.read(reinterpret_cast<char*>(&frame->stride), 4);

    uint8_t tierVal{}, flags{};
    file.read(reinterpret_cast<char*>(&tierVal), 1);
    file.read(reinterpret_cast<char*>(&flags), 1);

    frame->tier               = static_cast<ResolutionTier>(tierVal);
    frame->unpackedAlpha      = (flags & 0x01) != 0;
    frame->premultipliedAlpha = (flags & 0x02) != 0;
    frame->isKeyframe         = (flags & 0x04) != 0;

    file.read(reinterpret_cast<char*>(&frame->timestamp), 8);

    uint64_t pixelSize{};
    file.read(reinterpret_cast<char*>(&pixelSize), 8);
    if (!file || frame->tier != tier || (flags & ~7u) || !std::isfinite(frame->timestamp)
        || !frame_disk::validLayout(frame->width, frame->height, frame->stride, pixelSize)
        || !frame_disk::completePayload(file, pixelSize))
        return {};

    frame->pixels.resize(static_cast<size_t>(pixelSize));
    file.read(reinterpret_cast<char*>(frame->pixels.data()),
              static_cast<std::streamsize>(pixelSize));

    if (!file) {
        spdlog::warn("DiskFrameCache: truncated frame file '{}'", pathToUtf8(path));
        return nullptr;
    }

    return frame;
}

// ─── Eviction ───────────────────────────────────────────────────────────────

void DiskFrameCache::updateStatsLocked()
{
    m_entryCount.store(m_diskIndex.size());
    m_diskUsed.store(m_diskIndex.bytes());
}

void DiskFrameCache::evictMedia(uint64_t mediaId, bool unregister)
{
    std::lock_guard maintenance(m_maintenance);
    std::unique_lock lock(m_mutex);
    auto it = m_mediaToHash.find(mediaId);
    if (it == m_mediaToHash.end()) return;
    const auto hash = it->second.hash;
    if (unregister) m_mediaToHash.erase(it);
    for (auto& [id, reg] : m_mediaToHash)
        if (reg.hash == hash) reg.revision = ++m_revision;
    const auto victims = m_diskIndex.matching([&](const DiskKey& k) {
        return k.pathHash == hash;
    });
    // Failed unlinks must not leave stale frames readable in this session.
    for (const auto& key : victims) m_diskIndex.invalidate(key);
    updateStatsLocked();
    lock.unlock();
    removeFiles(victims);
}

void DiskFrameCache::removeFiles(const std::vector<DiskKey>& keys, bool trim)
{
    const size_t budget = m_budget.load();
    for (const auto& k : keys) {
        if (trim && m_diskUsed.load() <= budget - budget / 10) break;
        const auto path = framePath(k.pathHash, k.frameNumber, static_cast<ResolutionTier>(k.tier));
        std::error_code ec;
        const auto dir = path.parent_path();
        if (std::filesystem::is_symlink(dir, ec) || ec
            || std::filesystem::is_symlink(dir.parent_path(), ec) || ec) continue;
        std::filesystem::remove(path, ec);
        if (ec) continue;
        std::lock_guard lock(m_mutex);
        m_diskIndex.erase(k);
        updateStatsLocked();
    }
}

void DiskFrameCache::enforceBudget()
{
    std::unique_lock lock(m_mutex);
    const auto victims = m_diskIndex.oldestOverBudget(m_budget.load());
    lock.unlock();
    removeFiles(victims, true);
}

void DiskFrameCache::scanExistingCache()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto root = m_cacheDir / "frames";
    decltype(m_diskIndex) index;
    if (!fs::is_symlink(root, ec)) {
        for (fs::directory_iterator dir(root, ec), end; !ec && dir != end; dir.increment(ec)) {
            std::error_code err;
            if (!dir->is_directory(err) || err || dir->is_symlink(err) || err) continue;
            const auto hash = pathToUtf8(dir->path().filename());
            if (hash.size() != 16 || hash.find_first_not_of("0123456789abcdef") != std::string::npos)
                continue;
            for (fs::directory_iterator f(dir->path(), err); !err && f != end; f.increment(err)) {
                std::error_code fe;
                if (f->path().extension() != ".bin" || !f->is_regular_file(fe) || fe
                    || f->is_symlink(fe) || fe) continue;
                auto stem = pathToUtf8(f->path().stem());
                int64_t number{};
                const auto last = stem.data() + stem.size();
                auto [sep, status] = std::from_chars(stem.data(), last, number);
                if (status != std::errc{} || last - sep != 2 || *sep != '_'
                    || sep[1] < '0' || sep[1] > '2') continue;
                const auto tier = static_cast<uint8_t>(sep[1] - '0');
                if (framePath(hash, number, static_cast<ResolutionTier>(tier)) != f->path()) continue;
                auto bytes = f->file_size(fe);
                if (fe) continue;
                auto time = f->last_write_time(fe);
                if (!fe) index.insert({hash, number, tier}, static_cast<size_t>(bytes), time);
            }
        }
    }
    {
        std::lock_guard lock(m_mutex);
        m_diskIndex = std::move(index);
        updateStatsLocked();
    }
    enforceBudget();
}

void DiskFrameCache::setCacheDirectory(const std::filesystem::path& dir)
{
    std::lock_guard maintenance(m_maintenance);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return;
    {
        std::lock_guard lock(m_mutex);
        m_cacheDir = dir;
        for (auto& [id, reg] : m_mediaToHash) reg.revision = ++m_revision;
        m_writeQueue.clear();
        m_queuedBytes = 0;
        m_diskIndex = {};
        updateStatsLocked();
    }
    scanExistingCache();
}

void DiskFrameCache::setBudget(size_t budgetBytes)
{
    std::lock_guard maintenance(m_maintenance);
    m_budget = budgetBytes;
    enforceBudget();
}

} // namespace rt
