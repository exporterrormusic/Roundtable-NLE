/*
 * SegmentRenderCache.cpp — see SegmentRenderCache.h for the contract.
 *
 * Two-level store: an in-memory LRU (the hot path) backed by an optional disk
 * cache (enableDiskCache) so pre-rendered segments survive an app restart.
 * Disk keys are (tick, tier, configHash) — content-addressed, so a file is
 * valid in any session whose config hashes equal; an edit changes the hash and
 * thus the filename, so a stale frame can never be served.  Writes go through a
 * background thread (write-behind); reads are synchronous on an in-memory miss.
 */

#include "cache/SegmentRenderCache.h"
#include "PathUtils.h"
#include "project/RenderStateHash.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <string_view>
#include <system_error>
#include <vector>

namespace rt {

namespace {
template <typename T>
void writePod(std::ofstream& os, const T& v)
{
    os.write(reinterpret_cast<const char*>(&v), sizeof(T));
}
template <typename T>
bool readPod(std::ifstream& is, T& v)
{
    return static_cast<bool>(is.read(reinterpret_cast<char*>(&v), sizeof(T)));
}

// "seg<hash version>_<tier>_<tick>_<hash16hex>.rtsc". Up to version 5 the
// name had no version in it, so "seg_..." is outdated as well.
constexpr std::string_view kNameStart = "seg";
constexpr std::string_view kNameEnd   = ".rtsc";

std::string currentNameStart()
{
    return std::string(kNameStart) + std::to_string(kRenderStateHashVersion) + "_";
}

void removeOutdated(const std::vector<std::filesystem::path>& files,
                    const std::stop_token& stop)
{
    size_t removed = 0;
    for (const auto& file : files) {
        if (stop.stop_requested()) break;   // the next session goes on
        std::error_code ec;
        removed += std::filesystem::remove(file, ec) ? 1 : 0;
    }
    if (removed > 0)
        spdlog::info("SegmentRenderCache: removed {} of {} files an older version made",
                     removed, files.size());
}
} // namespace

SegmentRenderCache::SegmentRenderCache(size_t budgetBytes)
    : m_budgetBytes(budgetBytes)
{
}

SegmentRenderCache::~SegmentRenderCache()
{
    // Writes what is queued, then stops (before the members it uses go).
    m_writer.stop();
}

// ── In-memory store ─────────────────────────────────────────────────────────

void SegmentRenderCache::dropEntry_locked(Map::iterator it)
{
    m_curBytes -= it->second.bytes;
    m_lru.erase(it->second.lruIt);
    m_entries.erase(it);
}

void SegmentRenderCache::evictToFit_locked()
{
    // Evict least-recently-used (LRU tail) until within budget.  Never evict
    // the very last entry below budget — if a single frame exceeds the whole
    // budget we still keep it (the alternative is never caching at all).
    while (m_curBytes > m_budgetBytes && m_lru.size() > 1) {
        const Key victim = m_lru.back();
        auto it = m_entries.find(victim);
        if (it == m_entries.end()) { m_lru.pop_back(); continue; }  // defensive
        dropEntry_locked(it);
    }
}

void SegmentRenderCache::insertMemory_locked(const Key& key, uint64_t configHash,
                                             std::shared_ptr<CachedFrame> frame)
{
    const size_t bytes = frame->memoryUsage();
    if (auto existing = m_entries.find(key); existing != m_entries.end())
        dropEntry_locked(existing);

    m_lru.push_front(key);
    Entry e;
    e.configHash = configHash;
    e.frame      = std::move(frame);
    e.bytes      = bytes;
    e.lruIt      = m_lru.begin();
    m_entries.emplace(key, std::move(e));
    m_curBytes += bytes;

    evictToFit_locked();
}

void SegmentRenderCache::put(int64_t tick, ResolutionTier tier,
                             uint64_t configHash,
                             std::shared_ptr<CachedFrame> frame)
{
    if (!frame) return;
    const Key key{tick, static_cast<uint8_t>(tier)};
    {
        std::lock_guard lk(m_mtx);
        insertMemory_locked(key, configHash, frame);
        if (m_diskEnabled)
            enqueueDiskWrite(DiskKey{tick, static_cast<uint8_t>(tier), configHash},
                             std::move(frame));
    }
}

std::shared_ptr<CachedFrame> SegmentRenderCache::get(int64_t tick,
                                                     ResolutionTier tier,
                                                     uint64_t configHash)
{
    const Key key{tick, static_cast<uint8_t>(tier)};
    uint64_t generation;
    const DiskKey dk{tick, key.tier, configHash};
    {
        std::lock_guard lk(m_mtx);
        auto it = m_entries.find(key);
        if (it != m_entries.end()) {
            if (it->second.configHash == configHash) {
                m_lru.splice(m_lru.begin(), m_lru, it->second.lruIt);  // MRU
                return it->second.frame;
            }
            dropEntry_locked(it);   // stale memory entry — fall through to disk
        }
        if (!m_diskEnabled || !m_diskIndex.contains(dk)) return nullptr;
        generation = m_generation;
    }
    auto frame = readFrameFromDisk(diskPathFor(dk), dk);
    std::lock_guard lk(m_mtx);
    if (generation != m_generation || !m_diskIndex.contains(dk)) return {};
    if (!frame) {
        eraseDiskLocked(dk, true);
        return {};
    }
    // Do not replace a newer in-memory result that arrived during the read.
    if (!m_entries.contains(key)) insertMemory_locked(key, configHash, frame);
    return frame;
}

bool SegmentRenderCache::hasFresh(int64_t tick, ResolutionTier tier,
                                  uint64_t configHash) const
{
    const Key key{tick, static_cast<uint8_t>(tier)};
    std::lock_guard lk(m_mtx);
    auto it = m_entries.find(key);
    if (it != m_entries.end() && it->second.configHash == configHash)
        return true;
    return m_diskEnabled && m_diskIndex.contains({tick, key.tier, configHash});
}

bool SegmentRenderCache::hasCandidate(int64_t tick, ResolutionTier tier) const
{
    const Key key{tick, static_cast<uint8_t>(tier)};
    std::lock_guard lk(m_mtx);
    return m_entries.find(key) != m_entries.end()
        || m_diskCandidateCounts.find(key) != m_diskCandidateCounts.end();
}

void SegmentRenderCache::clear()
{
    // In-memory only: disk entries persist intentionally (that's the point).
    std::lock_guard lk(m_mtx);
    ++m_generation;
    m_entries.clear();
    m_lru.clear();
    m_curBytes = 0;
}

void SegmentRenderCache::invalidateRange(int64_t fromTick, int64_t toTick)
{
    std::lock_guard lk(m_mtx);
    ++m_generation;
    for (auto it = m_entries.begin(); it != m_entries.end(); ) {
        if (it->first.tick >= fromTick && it->first.tick <= toTick) {
            const auto cur = it++;
            dropEntry_locked(cur);
        } else {
            ++it;
        }
    }
}

void SegmentRenderCache::setBudgetBytes(size_t budgetBytes)
{
    std::lock_guard lk(m_mtx);
    m_budgetBytes = budgetBytes;
    evictToFit_locked();
}

size_t SegmentRenderCache::sizeBytes() const
{
    std::lock_guard lk(m_mtx);
    return m_curBytes;
}

size_t SegmentRenderCache::count() const
{
    std::lock_guard lk(m_mtx);
    return m_entries.size();
}

// ── Disk persistence ────────────────────────────────────────────────────────

void SegmentRenderCache::enableDiskCache(const std::filesystem::path& dir,
                                         size_t budgetBytes)
{
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        spdlog::warn("SegmentRenderCache: cannot create disk dir '{}': {}",
                     rt::pathToUtf8(dir), ec.message());
        return;
    }
    std::call_once(m_diskInit, [&] {
        m_diskDir = dir;
        m_diskBudget = budgetBytes;
        auto outdated = scanDiskCache();
        enforceDiskBudget();
        std::lock_guard lock(m_mtx);
        m_writer.start("SegmentRenderCache writer",
                       [this, outdated = std::move(outdated)](std::stop_token stop) {
                           removeOutdated(outdated, stop);
                           diskWriterLoop(stop);
                       });
        m_diskEnabled = true;
    });
}

std::filesystem::path SegmentRenderCache::diskPathFor(const DiskKey& k) const
{
    char name[80];
    std::snprintf(name, sizeof(name), "%s%u_%lld_%016llx.rtsc",
                  currentNameStart().c_str(),
                  static_cast<unsigned>(k.tier),
                  static_cast<long long>(k.tick),
                  static_cast<unsigned long long>(k.configHash));
    return m_diskDir / name;
}

bool SegmentRenderCache::parseDiskName(const std::string& filename, DiskKey& out)
{
    const std::string prefix = currentNameStart();
    if (filename.size() <= prefix.size() + kNameEnd.size()) return false;
    if (!filename.starts_with(prefix) || !filename.ends_with(kNameEnd)) return false;

    const char* p   = filename.data() + prefix.size();
    const char* end = filename.data() + filename.size() - kNameEnd.size();

    auto nextSep = [&](const char* from) -> const char* {
        for (const char* c = from; c < end; ++c) if (*c == '_') return c;
        return nullptr;
    };
    const char* sep1 = nextSep(p);
    if (!sep1) return false;
    const char* sep2 = nextSep(sep1 + 1);
    if (!sep2) return false;

    unsigned tier = 0; int64_t tick = 0; uint64_t hash = 0;
    if (std::from_chars(p, sep1, tier).ec != std::errc{}) return false;
    if (std::from_chars(sep1 + 1, sep2, tick).ec != std::errc{}) return false;
    if (std::from_chars(sep2 + 1, end, hash, 16).ec != std::errc{}) return false;
    if (tier > static_cast<unsigned>(ResolutionTier::Quarter)) return false;

    out.tier       = static_cast<uint8_t>(tier);
    out.tick       = tick;
    out.configHash = hash;
    return true;
}

bool SegmentRenderCache::writeFrameToDisk(const std::filesystem::path& path,
                                          const DiskKey& k,
                                          const CachedFrame& frame) const
{
    std::ofstream os(path, std::ios::binary | std::ios::trunc);
    if (!os) return false;

    const uint32_t width  = frame.width;
    const uint32_t height = frame.height;
    const uint32_t stride = frame.stride ? frame.stride : frame.width * 4;
    const uint8_t  flags  = static_cast<uint8_t>((frame.unpackedAlpha ? 1 : 0)
                                               | (frame.premultipliedAlpha ? 2 : 0));
    const uint64_t sz     = frame.pixels.size();

    writePod(os, kDiskMagic);
    writePod(os, kDiskVersion);
    writePod(os, k.tick);
    writePod(os, k.tier);
    writePod(os, k.configHash);
    writePod(os, width);
    writePod(os, height);
    writePod(os, stride);
    writePod(os, flags);
    writePod(os, sz);
    os.write(reinterpret_cast<const char*>(frame.pixels.data()),
             static_cast<std::streamsize>(sz));
    os.close();
    return static_cast<bool>(os);
}

std::shared_ptr<CachedFrame> SegmentRenderCache::readFrameFromDisk(
    const std::filesystem::path& path, const DiskKey& k) const
{
    std::ifstream is(path, std::ios::binary);
    if (!is) return nullptr;

    uint32_t magic = 0, version = 0;
    if (!readPod(is, magic) || magic != kDiskMagic) return nullptr;
    if (!readPod(is, version) || version != kDiskVersion) return nullptr;

    int64_t  tick = 0; uint8_t tier = 0; uint64_t hash = 0;
    uint32_t width = 0, height = 0, stride = 0; uint8_t flags = 0; uint64_t sz = 0;
    if (!readPod(is, tick) || !readPod(is, tier) || !readPod(is, hash)) return nullptr;
    if (!readPod(is, width) || !readPod(is, height) || !readPod(is, stride)) return nullptr;
    if (!readPod(is, flags) || !readPod(is, sz)) return nullptr;

    // Defensive: the file must describe exactly the key we asked for, and a
    // sane pixel count (guards against a truncated/corrupt or colliding file).
    if (tick != k.tick || tier != k.tier || hash != k.configHash) return nullptr;
    if ((flags & ~3u) || !frame_disk::validLayout(width, height, stride, sz)
        || !frame_disk::completePayload(is, sz)) return {};

    auto frame = std::make_shared<CachedFrame>();
    frame->width              = width;
    frame->height             = height;
    frame->stride             = stride;
    frame->tier               = static_cast<ResolutionTier>(tier);
    frame->unpackedAlpha      = (flags & 1) != 0;
    frame->premultipliedAlpha = (flags & 2) != 0;
    frame->pixels.resize(static_cast<size_t>(sz));
    if (!is.read(reinterpret_cast<char*>(frame->pixels.data()),
                 static_cast<std::streamsize>(sz)))
        return nullptr;
    return frame;
}

void SegmentRenderCache::enqueueDiskWrite(const DiskKey& k,
                                          std::shared_ptr<CachedFrame> frame)
{
    // Called under m_mtx. Keep demand reads independent of file writes.
    const auto bytes = frame->pixels.size();
    if (m_diskIndex.contains(k) || bytes > m_diskBudget
        || !frame_disk::validLayout(frame->width, frame->height,
                                    frame->stride ? frame->stride : frame->width * 4, bytes))
        return;
    for (const auto& item : m_writeQueue)
        if (item.key == k) return;
    while (m_writeQueue.size() >= kMaxWriteQueue || m_queuedBytes + bytes > frame_disk::maxQueueBytes) {
        m_queuedBytes -= m_writeQueue.front().frame->pixels.size();
        m_writeQueue.pop_front();
    }
    m_queuedBytes += bytes;
    m_writeQueue.push_back({k, std::move(frame)});
    m_writerCv.notify_one();
}

void SegmentRenderCache::diskWriterLoop(std::stop_token stop)
{
    // Drain the bounded queue at shutdown so completed renders persist.
    for (;;) {
        std::unique_lock lock(m_mtx);
        m_writerCv.wait(lock, stop, [this] { return !m_writeQueue.empty(); });
        if (m_writeQueue.empty()) return;
        auto job = std::move(m_writeQueue.front());
        m_writeQueue.pop_front();
        m_queuedBytes -= job.frame->pixels.size();
        if (m_diskIndex.contains(job.key)) continue;
        lock.unlock();

        const auto path = diskPathFor(job.key);
        frame_disk::StagedFrame staged(path);
        if (!writeFrameToDisk(staged.path(), job.key, *job.frame)) continue;
        std::error_code ec;
        const auto size = std::filesystem::file_size(staged.path(), ec);
        if (ec || !staged.commit(path)) continue;
        lock.lock();
        if (m_diskIndex.insert(job.key, static_cast<size_t>(size)))
            ++m_diskCandidateCounts[{job.key.tick, job.key.tier}];
        lock.unlock();
        enforceDiskBudget();
    }
}

std::vector<std::filesystem::path> SegmentRenderCache::scanDiskCache()
{
    std::error_code ec;
    std::vector<std::filesystem::path> outdated;
    decltype(m_diskIndex) index;
    decltype(m_diskCandidateCounts) counts;
    for (std::filesystem::directory_iterator it(m_diskDir, ec), end;
         it != end && !ec; it.increment(ec)) {
        std::error_code err;
        if (!it->is_regular_file(err) || err || it->is_symlink(err) || err) continue;
        DiskKey k;
        const std::string name = pathToUtf8(it->path().filename());
        if (!parseDiskName(name, k)) {
            if (name.starts_with(kNameStart) && name.ends_with(kNameEnd)
                && !name.starts_with(currentNameStart()))
                outdated.push_back(it->path());
            continue;
        }
        if (it->path() != diskPathFor(k)) continue;
        auto bytes = it->file_size(err);
        if (err) continue;
        auto mtime = it->last_write_time(err);
        if (!err && index.insert(k, static_cast<size_t>(bytes), mtime))
            ++counts[{k.tick, k.tier}];
    }
    std::lock_guard lock(m_mtx);
    m_diskIndex = std::move(index);
    m_diskCandidateCounts = std::move(counts);
    return outdated;
}

void SegmentRenderCache::eraseDiskLocked(const DiskKey& k, bool invalid)
{
    const bool readable = m_diskIndex.contains(k);
    if (invalid) m_diskIndex.invalidate(k);
    else m_diskIndex.erase(k);
    if (!readable) return;
    auto it = m_diskCandidateCounts.find({k.tick, k.tier});
    if (it != m_diskCandidateCounts.end() && --it->second == 0)
        m_diskCandidateCounts.erase(it);
}

void SegmentRenderCache::enforceDiskBudget()
{
    std::unique_lock lock(m_mtx);
    const auto victims = m_diskIndex.oldestOverBudget(m_diskBudget);
    lock.unlock();
    for (const auto& k : victims) {
        std::error_code ec;
        std::filesystem::remove(diskPathFor(k), ec);
        if (ec) continue;
        std::lock_guard lk(m_mtx);
        eraseDiskLocked(k);
        if (m_diskIndex.bytes() <= m_diskBudget - m_diskBudget / 10) break;
    }
}

} // namespace rt
