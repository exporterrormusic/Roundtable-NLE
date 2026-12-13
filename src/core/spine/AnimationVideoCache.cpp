/*
 * AnimationVideoCache.cpp — pre-rendered Spine animation cache manager.
 *
 * Manages an on-disk cache of VP9+alpha WebM files for Spine character
 * animations.  On lookup miss, queues background pre-renders via
 * SpinePrerenderer.  On hit, returns decoded frames via MediaPool.
 */

#include "AnimationVideoCache.h"

#ifdef ROUNDTABLE_HAS_SPINE

#include "SpinePrerenderer.h"
#include "SpineEngine.h"
#include "SpineAnimation.h"

#include "PathUtils.h"
#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>

namespace fs = std::filesystem;

namespace rt {

// ─── Construction / Destruction ──────────────────────────────────────────────

AnimationVideoCache::AnimationVideoCache(MediaPool* pool,
                                           const std::string& cacheDir,
                                           const std::string& assetsDir)
    : m_cacheDir(utf8ToPath(cacheDir))
    , m_assetsDir(assetsDir)
    , m_mediaPool(pool)
{
}

AnimationVideoCache::~AnimationVideoCache()
{
    // Signal all worker threads to stop and wait for them
    {
        std::lock_guard lock(m_mutex);
        m_stopWorker = true;
    }
    m_jobCv.notify_all();
    for (auto& t : m_workerThreads)
        t.stop();

    // Release media handles
    clear();
}

void AnimationVideoCache::addWorkerThread()
{
    WorkerThread worker;
    worker.start("AnimCache worker " + std::to_string(m_workerThreads.size() + 1),
                 [this](std::stop_token) { workerLoop(); });
    m_workerThreads.push_back(std::move(worker));
}

// ─── Key / Path helpers ──────────────────────────────────────────────────────

std::string AnimationVideoCache::makeKey(const std::string& charName,
                                          const std::string& outfit,
                                          const std::string& animName)
{
    return charName + "|" + outfit + "|" + animName;
}

std::filesystem::path AnimationVideoCache::cachePath(const std::string& charName,
                                                       const std::string& outfit,
                                                       const std::string& animName,
                                                       SpineCacheFormat fmt) const
{
    std::string fmtDir = formatDirName(fmt);
    const char* ext = (fmt == SpineCacheFormat::ProRes4444) ? ".mov" : ".mp4";
    return m_cacheDir / fmtDir / utf8ToPath(charName) / utf8ToPath(outfit) / utf8ToPath(animName + ext);
}

// ─── Inventory scan ──────────────────────────────────────────────────────────

void AnimationVideoCache::scanCacheDirectory()
{
    // Scan outside the lock. Live render results take precedence, and
    // concurrent removals invalidate this snapshot.
    uint64_t revision;
    {
        std::lock_guard lock(m_mutex);
        revision = m_inventoryRevision;
    }
    std::unordered_map<std::string, AnimCacheEntry> discovered;
    auto children = [](const fs::path& dir) {
        std::vector<fs::directory_entry> files;
        std::error_code ec;
        fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
        for (; !ec && it != fs::directory_iterator{}; it.increment(ec))
            if (!it->is_symlink(ec) && !ec) files.push_back(*it);
        return files;
    };
    for (const auto* format : {"H264_Green", "H264_Blue", "H264_Custom", "ProRes"}) {
        std::error_code ec;
        for (const auto& character : children(m_cacheDir / format)) {
            if (!character.is_directory(ec)) continue;
            const auto name = pathToUtf8(character.path().filename());
            for (const auto& outfitDir : children(character.path())) {
                if (!outfitDir.is_directory(ec)) continue;
                const auto outfit = pathToUtf8(outfitDir.path().filename());
                const auto files = children(outfitDir.path());
                std::unordered_set<fs::path> interrupted;
                for (const auto& f : files) {
                    // A legacy marker does not identify an extension or owner.
                    if (f.path().extension() == ".rendering") interrupted.insert(f.path().stem());
                }
                for (const auto& file : files) {
                    const auto ext = file.path().extension();
                    if (ext != ".mov" && ext != ".mp4" && ext != ".webm") continue;
                    if (!file.is_regular_file(ec) || interrupted.contains(file.path().stem())) continue;
                    const auto bytes = file.file_size(ec);
                    if (ec || !bytes) continue;
                    const auto generated = file.last_write_time(ec);
                    if (ec) continue;
                    const auto animation = pathToUtf8(file.path().stem());
                    const auto key = makeKey(name, outfit, animation);
                    auto& entry = discovered[key];
                    const auto existing = entry.videoPath.extension();
                    if (existing == ".mp4" || (existing == ".mov" && ext != ".mp4")) continue;
                    entry.characterName = name;
                    entry.outfit = outfit;
                    entry.animationName = animation;
                    entry.videoPath = file.path();
                    entry.fileSizeBytes = bytes;
                    // A legacy file has no recorded source signature. Its own
                    // timestamp predates edits made while the project was closed.
                    entry.skelModTime = generated;
                }
            }
        }
    }
    const auto count = discovered.size();
    {
        std::lock_guard lock(m_mutex);
        if (revision != m_inventoryRevision) return;
        m_entries.merge(discovered);
    }
    spdlog::info("AnimCache: scanned {} cached animation videos", count);
}

// ─── Lookup ──────────────────────────────────────────────────────────────────

size_t AnimationVideoCache::entryCount() const
{
    std::lock_guard lock(m_mutex);
    return m_entries.size();
}

bool AnimationVideoCache::hasVideo(const std::string& characterName,
                                    const std::string& outfit,
                                    const std::string& animationName) const
{
    std::lock_guard lock(m_mutex);
    return m_entries.count(makeKey(characterName, outfit, animationName)) > 0;
}

const AnimCacheEntry* AnimationVideoCache::getEntry(const std::string& characterName,
                                                      const std::string& outfit,
                                                      const std::string& animationName) const
{
    std::lock_guard lock(m_mutex);
    auto it = m_entries.find(makeKey(characterName, outfit, animationName));
    if (it != m_entries.end()) return &it->second;
    return nullptr;
}

bool AnimationVideoCache::hasAnyForCharacter(const std::string& characterName) const
{
    std::lock_guard lock(m_mutex);
    for (const auto& [key, entry] : m_entries) {
        if (entry.characterName == characterName)
            return true;
    }
    return false;
}

size_t AnimationVideoCache::countForCharacter(const std::string& characterName) const
{
    std::lock_guard lock(m_mutex);
    size_t count = 0;
    for (const auto& [key, entry] : m_entries) {
        if (entry.characterName == characterName)
            ++count;
    }
    return count;
}

size_t AnimationVideoCache::countForCharacterOutfit(const std::string& characterName,
                                                      const std::string& outfit) const
{
    std::lock_guard lock(m_mutex);
    size_t count = 0;
    for (const auto& [key, entry] : m_entries) {
        if (entry.characterName == characterName && entry.outfit == outfit)
            ++count;
    }
    return count;
}

std::string AnimationVideoCache::codecForCharacterOutfit(const std::string& characterName,
                                                          const std::string& outfit) const
{
    std::lock_guard lock(m_mutex);
    for (const auto& [key, entry] : m_entries) {
        if (entry.characterName == characterName && entry.outfit == outfit) {
            auto ext = pathToUtf8(entry.videoPath.extension());
            // Normalize to lowercase for comparison
            for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (ext == ".mov")  return "ProRes 4444";
            if (ext == ".mxf")  return "DNxHD";
            if (ext == ".mp4")  return "H.264";
            if (ext == ".webm") return "VP9";
            return ext;  // fallback: raw extension
        }
    }
    return {};
}

MediaHandle AnimationVideoCache::getMediaHandleLocked(const std::string& characterName,
                                                      const std::string& outfit,
                                                      const std::string& animationName)
{
    // PRECONDITION: m_mutex held by caller.
    if (!m_mediaPool) return InvalidMedia;

    auto key = makeKey(characterName, outfit, animationName);
    auto it = m_entries.find(key);
    if (it == m_entries.end()) return InvalidMedia;

    auto& entry = it->second;
    if (entry.mediaHandle == 0) {
        entry.mediaHandle = m_mediaPool->open(entry.videoPath);
        if (entry.mediaHandle != 0) {
            // Fill in stream info
            const auto info = m_mediaPool->getInfo(entry.mediaHandle);
            if (info) {
                entry.width      = info->width;
                entry.height     = info->height;
                entry.fps        = static_cast<int>(std::round(info->fps));
                entry.duration   = static_cast<float>(info->duration);
                entry.frameCount = info->frameCount;
            }
        }
    }
    return entry.mediaHandle;
}

MediaHandle AnimationVideoCache::getMediaHandle(const std::string& characterName,
                                                  const std::string& outfit,
                                                  const std::string& animationName)
{
    std::lock_guard lock(m_mutex);
    return getMediaHandleLocked(characterName, outfit, animationName);
}

std::shared_ptr<CachedFrame> AnimationVideoCache::getFrame(
    const std::string& characterName,
    const std::string& outfit,
    const std::string& animationName,
    int64_t frameNumber)
{
    // Hold m_mutex across BOTH the handle resolution and the decode.  If we
    // released the lock between the two (as the old getMediaHandle()-then-
    // decode form did), a concurrent removeEntry()/clear() could release the
    // MediaHandle out from under the in-flight decode → use-after-release in
    // MediaPool (D2).  m_mediaPool->getFrame() does not call back into this
    // cache, so holding m_mutex here cannot deadlock.  The cost is that
    // cache decodes serialise against entry mutations, which is acceptable:
    // getFrame() is only used for thumbnail generation, not the hot
    // per-frame composite path (which uses getMediaHandle() + MediaPool
    // directly).
    std::lock_guard lock(m_mutex);

    MediaHandle handle = getMediaHandleLocked(characterName, outfit, animationName);
    if (handle == InvalidMedia || !m_mediaPool) return nullptr;

    // Half tier with the nomH fix (uses nominal height h/2 for scale
    // computation) gives adequate quality: 960×960 for Bahamut, 548×959
    // for Wells.  Full tier exceeded the frame cache and caused thrashing.
    return m_mediaPool->getFrame(handle, frameNumber, ResolutionTier::Half, false);
}

// ─── Pre-rendering ───────────────────────────────────────────────────────────

void AnimationVideoCache::queueRender(const std::string& characterName,
                                        const std::string& outfit,
                                        const std::string& animationName,
                                        bool talking)
{
    // Talking variants use "{animName}_talk" as the cache key / filename
    const std::string cacheAnimName = talking ? (animationName + "_talk") : animationName;

    {
        std::lock_guard lock(m_mutex);
        const std::string key = makeKey(characterName, outfit, cacheAnimName);

        // If the user explicitly re-queues a render for an outfit that
        // was previously deleted (mid-render guard still active), clear
        // the guard BEFORE the in-progress check so a still-in-flight
        // render of this outfit is accepted instead of discarded.
        m_deletingOutfits.erase(characterName + "|" + outfit);

        // Skip if already cached or in-progress
        if (m_entries.count(key) > 0 || m_pendingKeys.count(key) > 0) return;

        m_pendingKeys.insert(key);
        m_jobQueue.push_back({characterName, outfit, animationName, talking});

        // Lazy-start the worker thread pool.
        // Use only 1 worker for GPU-accelerated encoding: NVENC has a
        // hard session limit (3-5 on consumer GPUs) and multiple
        // simultaneous Vulkan render+readback operations on the shared
        // graphics queue can corrupt output.  NVENC is fast enough that
        // one GPU worker saturates the encoder; the bottleneck is the
        // Vulkan rendering, which serialises on the graphics queue anyway.
        if (m_workerThreads.empty()) {
            constexpr unsigned numWorkers = 1;
            spdlog::info("AnimCache: starting {} worker thread(s)", numWorkers);
            for (unsigned i = 0; i < numWorkers; ++i)
                addWorkerThread();
        }
    }
    m_jobCv.notify_one();

    spdlog::info("AnimCache: queued pre-render '{}' / '{}' / '{}' (talk={})",
                 characterName, outfit, animationName, talking);
}

void AnimationVideoCache::queueAllAnimations(const std::string& characterName,
                                               const std::string& outfit)
{
    // Load skeleton to enumerate animations
    SpineEngine engine;
    auto paths = SpineEngine::resolvePaths(m_assetsDir, characterName,
                                            outfit, CharacterStance::Default);
    if (!paths.valid) {
        spdlog::warn("AnimCache: cannot resolve paths for '{}' / '{}'",
                     characterName, outfit);
        return;
    }

    if (!engine.loadSkeleton(paths.skelPath, paths.atlasPath)) {
        spdlog::warn("AnimCache: cannot load skeleton for '{}' / '{}'",
                     characterName, outfit);
        return;
    }

    auto anims = engine.animation().listAnimations();

    // Detect whether this skeleton has a talk animation at all
    bool hasTalkAnim = !engine.animation().detectTalkAnimation().empty();

    for (const auto& anim : anims) {
        // Skip zero-duration animations (talk_end)
        if (anim.duration <= 0.0f) continue;
        // Skip talk_start (very short, not a body animation)
        if (anim.name == "talk_start") continue;

        // Queue the normal (non-talking) version
        queueRender(characterName, outfit, anim.name, false);

        // Queue the talking version if the skeleton has a talk animation
        if (hasTalkAnim) {
            queueRender(characterName, outfit, anim.name, true);
        }
    }
}

bool AnimationVideoCache::isRendering() const
{
    std::lock_guard lock(m_mutex);
    return !m_pendingKeys.empty();
}

size_t AnimationVideoCache::pendingCount() const
{
    std::lock_guard lock(m_mutex);
    return m_pendingKeys.size();
}

bool AnimationVideoCache::hasPendingForCharacterOutfit(const std::string& characterName,
                                                        const std::string& outfit) const
{
    std::lock_guard lock(m_mutex);
    std::string prefix = characterName + "|" + outfit + "|";
    for (const auto& key : m_pendingKeys) {
        if (key.compare(0, prefix.size(), prefix) == 0)
            return true;
    }
    return false;
}

std::string AnimationVideoCache::currentJobDescription() const
{
    std::lock_guard lock(m_mutex);
    return m_currentJobDesc;
}

void AnimationVideoCache::waitForAll()
{
    // Wait until the job queue is drained and no keys are pending
    std::unique_lock lock(m_mutex);
    m_jobCv.wait(lock, [this]() {
        return m_pendingKeys.empty() || m_stopWorker;
    });
}

void AnimationVideoCache::cancelAll()
{
    std::lock_guard lock(m_mutex);
    m_jobQueue.clear();
    m_pendingKeys.clear();
    // Note: if a job is currently rendering, it will complete.
    // The worker thread will find the queue empty and block.
}

// ─── Concurrent background worker threads ────────────────────────────────────────
// Multiple threads process render jobs concurrently. Each thread owns its
// own SpinePrerenderer with a per-thread CommandPool. All workers use GPU
// rasterization when Vulkan is available; queue submissions are serialised
// through GpuContext::graphicsQueueMutex().

void AnimationVideoCache::workerLoop()
{
    spdlog::info("AnimCache: worker thread started (tid={}, GPU rasterization enabled)",
                 std::hash<std::thread::id>{}(std::this_thread::get_id()) % 10000);

    // Each worker owns its own prerenderer — never shared between threads.
    std::unique_ptr<SpinePrerenderer> prerenderer;

    while (true) {
        RenderJob job;

        // Wait for a job or stop signal
        {
            std::unique_lock lock(m_mutex);
            m_jobCv.wait(lock, [this]() {
                return !m_jobQueue.empty() || m_stopWorker;
            });

            if (m_stopWorker) {
                spdlog::info("AnimCache: worker thread stopping");
                break;
            }

            job = std::move(m_jobQueue.front());
            m_jobQueue.pop_front();
        }

        // Talking variants use "{animName}_talk" for the cache key + output file
        const std::string cacheAnimName = job.isTalking
            ? (job.animName + "_talk") : job.animName;
        const std::string key = makeKey(job.charName, job.outfit, cacheAnimName);

        // Update current job description for UI display, and snapshot the
        // config the render section reads UNLOCKED below.  setEncoderFormat /
        // setChromaKeyColor / setCompletionCallback can fire on the UI thread
        // at any time; snapshotting under m_mutex serialises against them so
        // the unlocked render reads (and the std::function call) can't tear
        // (D1 / D3).
        SpineCacheFormat    encoderFmt;
        uint8_t             chromaR, chromaG, chromaB;
        AnimCacheCompleteFn completeFn;
        {
            std::lock_guard lock(m_mutex);
            m_currentJobDesc = job.charName + " / " + job.outfit + " / "
                             + job.animName + (job.isTalking ? " [talk]" : "");
            encoderFmt = m_encoderFormat;
            chromaR    = m_chromaKeyR;
            chromaG    = m_chromaKeyG;
            chromaB    = m_chromaKeyB;
            completeFn = m_completeFn;
        }

        try {
            // Create prerenderer lazily (owned entirely by this thread)
            if (!prerenderer) {
                prerenderer = std::make_unique<SpinePrerenderer>();
                prerenderer->setAssetsDir(m_assetsDir);
                // All workers use GPU when available — each has its own
                // CommandPool and queue submissions are mutex-serialised.
                prerenderer->setForceCPU(false);
            }

            PrerenderJob renderJob;
            renderJob.characterName = job.charName;
            renderJob.outfit        = job.outfit;
            renderJob.animationName = job.animName;   // actual Spine animation name (no _talk suffix)
            renderJob.isTalking     = job.isTalking;  // talk track blending flag
            renderJob.outputPath    = cachePath(job.charName, job.outfit, cacheAnimName, encoderFmt);
            renderJob.fps           = 60;
            // QP=22 ~halves bitrate vs QP=18 (~80 Mbps vs ~157 Mbps for 1632x3840
            // packed-alpha @60fps).  Lower bitrate = less PCIe traffic and less
            // NVDEC bandwidth contention when multiple characters share a shot,
            // which was causing 200-350ms decode hiccups visible as character
            // flickering / swapping.  Packed alpha is R=G=B=A so chroma is
            // constant; quality is dominated by Y precision and QP=22 is
            // visually lossless for this use.
            // CRF — chroma key formats use slightly lower CRF (better quality)
            // since the output is normal (not packed) height so bitrate is lower.
            renderJob.crf           = 22;
            // Map SpineCacheFormat → PrerenderFormat
            switch (encoderFmt) {
            case SpineCacheFormat::GreenScreen:
                renderJob.format = PrerenderFormat::GreenScreen;
                break;
            case SpineCacheFormat::BlueScreen:
                renderJob.format = PrerenderFormat::BlueScreen;
                break;
            case SpineCacheFormat::CustomColor:
                renderJob.format = PrerenderFormat::CustomColor;
                break;
            default:
                renderJob.format = PrerenderFormat::ProRes4444;
                break;
            }
            // Propagate chroma key colour
            renderJob.chromaKeyR = chromaR;
            renderJob.chromaKeyG = chromaG;
            renderJob.chromaKeyB = chromaB;

            // Render privately. An interruption cannot replace the previous
            // clip or leave a marker that implicates unrelated formats.
            const auto finalPath = renderJob.outputPath;
            fs::create_directories(finalPath.parent_path());
            const auto stage = finalPath.parent_path() /
                (".rt-render-" + std::to_string(std::random_device{}()));
            if (!fs::create_directory(stage))
                throw std::runtime_error("Unable to create render staging directory");
            struct Cleanup {
                fs::path path;
                ~Cleanup() {
                    std::error_code ec;
                    for (const auto* ext : {".mov", ".mp4", ".webm"}) {
                        auto file = path;
                        fs::remove(file.replace_extension(ext), ec);
                    }
                    fs::remove(path.parent_path(), ec);
                }
            } cleanup{stage / finalPath.filename()};
            renderJob.outputPath = cleanup.path;
            auto result = prerenderer->render(renderJob);

            {
                std::lock_guard lock(m_mutex);
                m_pendingKeys.erase(key);

                const auto deleting = m_deletingOutfits.contains(job.charName + "|" + job.outfit);
                if (result.success && !deleting) {
                    std::error_code ec;
                    auto target = finalPath;
                    target.replace_extension(result.outputPath.extension());
                    if (result.outputPath.parent_path() != stage
                        || !fs::is_regular_file(result.outputPath, ec) || ec
                        || !fs::file_size(result.outputPath, ec) || ec) {
                        result.success = false;
                        result.error = "Missing or incomplete staged render";
                    } else {
                        fs::rename(result.outputPath, target, ec);
                        if (ec) {
                            result.success = false;
                            result.error = "Cannot publish animation render: " + ec.message();
                        } else {
                            result.outputPath = target;
                        }
                    }
                }
                if (result.success) {
                    // Check if this outfit was deleted mid-render.
                    // If so, discard the rendered file and skip the entry
                    // so the deletion is truly persistent.
                    std::string outfitKey = job.charName + "|" + job.outfit;
                    if (m_deletingOutfits.count(outfitKey)) {
                        std::error_code rmEc;
                        fs::remove(result.outputPath, rmEc);
                        spdlog::info(
                            "AnimCache: discarded render for deleted outfit "
                            "'{}' / '{}' / '{}'",
                            job.charName, job.outfit, cacheAnimName);

                        // Clean up the deletion guard if no more pending
                        // keys exist for this outfit.
                        std::string prefix = outfitKey + "|";
                        bool hasMore = false;
                        for (const auto& pk : m_pendingKeys) {
                            if (pk.compare(0, prefix.size(), prefix) == 0) {
                                hasMore = true;
                                break;
                            }
                        }
                        if (!hasMore)
                            m_deletingOutfits.erase(outfitKey);
                    } else {
                        AnimCacheEntry entry;
                        entry.characterName = job.charName;
                        entry.outfit        = job.outfit;
                        entry.animationName = cacheAnimName;  // includes _talk suffix for talking variants
                        entry.videoPath     = result.outputPath;
                        entry.width         = result.width;
                        entry.height        = result.height;
                        entry.duration      = result.duration;
                        entry.frameCount    = result.frameCount;
                        entry.fps           = renderJob.fps;
                        entry.fileSizeBytes = result.fileSizeBytes;

                        std::error_code ec;
                        entry.skelModTime = fs::last_write_time(result.outputPath, ec);

                        m_entries[key] = std::move(entry);

                        spdlog::info("AnimCache: rendered '{}' / '{}' / '{}' → {}x{}, {} frames",
                                     job.charName, job.outfit, cacheAnimName,
                                     result.width, result.height, result.frameCount);

                    }
                } else {
                    spdlog::warn("AnimCache: render failed for '{}': {}",
                                 key, result.error);
                }
            }

            // Notify waitForAll() and anyone else waiting
            m_jobCv.notify_all();

            // Clear current job description
            {
                std::lock_guard lock2(m_mutex);
                m_currentJobDesc.clear();
            }

            if (completeFn) {
                completeFn(job.charName, job.outfit, cacheAnimName,
                           result.success);
            }

        } catch (const std::exception& ex) {
            spdlog::error("AnimCache: render failed for '{}': {}", key, ex.what());
            {
                std::lock_guard lock(m_mutex);
                m_pendingKeys.erase(key);
            }
            m_jobCv.notify_all();
            if (completeFn) {
                completeFn(job.charName, job.outfit, cacheAnimName, false);
            }
        }
    }

    spdlog::info("AnimCache: worker thread exited");
}

// ─── Maintenance ─────────────────────────────────────────────────────────────

void AnimationVideoCache::clear()
{
    std::lock_guard lock(m_mutex);
    ++m_inventoryRevision;
    if (m_mediaPool) {
        for (auto& [key, entry] : m_entries) {
            if (entry.mediaHandle != 0) {
                m_mediaPool->release(entry.mediaHandle);
                entry.mediaHandle = 0;
            }
        }
    }
    m_entries.clear();
}

void AnimationVideoCache::removeEntry(const std::string& characterName,
                                       const std::string& outfit,
                                       const std::string& animationName)
{
    std::lock_guard lock(m_mutex);
    ++m_inventoryRevision;
    auto key = makeKey(characterName, outfit, animationName);
    auto it = m_entries.find(key);
    if (it == m_entries.end()) return;

    // Release media handle
    if (m_mediaPool && it->second.mediaHandle != 0)
        m_mediaPool->release(it->second.mediaHandle);

    // Delete corrupt file on disk
    std::error_code ec;
    if (fs::exists(it->second.videoPath, ec))
        fs::remove(it->second.videoPath, ec);

    spdlog::info("AnimCache: removed bad entry '{}'", key);
    m_entries.erase(it);
}

void AnimationVideoCache::removeAllForCharacter(const std::string& characterName)
{
    std::lock_guard lock(m_mutex);
    ++m_inventoryRevision;

    // Collect keys to remove (only this character)
    std::vector<std::string> keysToRemove;
    for (const auto& [key, entry] : m_entries) {
        if (entry.characterName == characterName)
            keysToRemove.push_back(key);
    }

    // Release media handles and erase entries
    for (const auto& key : keysToRemove) {
        auto it = m_entries.find(key);
        if (it == m_entries.end()) continue;
        if (m_mediaPool && it->second.mediaHandle != 0)
            m_mediaPool->release(it->second.mediaHandle);
        m_entries.erase(it);
    }

    // Drop any queued (not yet dequeued) render jobs for this character
    for (auto it = m_jobQueue.begin(); it != m_jobQueue.end(); ) {
        if (it->charName == characterName) {
            const std::string cacheAnimName =
                it->isTalking ? (it->animName + "_talk") : it->animName;
            m_pendingKeys.erase(makeKey(characterName, it->outfit, cacheAnimName));
            it = m_jobQueue.erase(it);
        } else {
            ++it;
        }
    }

    // Any pending key still present for this character belongs to an
    // in-flight render (already dequeued by a worker).  Leave the key in
    // place — the worker erases it on completion — and mark its outfit as
    // deleted so the worker discards the result instead of re-adding an
    // entry.  Deriving the guards from m_entries would miss an outfit
    // whose FIRST render is still in flight (no completed entries yet),
    // and erasing the in-flight keys here would make the guard-cleanup
    // checks see "no more renders" prematurely.
    const std::string prefix = characterName + "|";
    for (const auto& pk : m_pendingKeys) {
        if (pk.compare(0, prefix.size(), prefix) != 0) continue;
        auto sep = pk.find('|', prefix.size());
        if (sep != std::string::npos)
            m_deletingOutfits.insert(pk.substr(0, sep));   // "char|outfit"
    }

    // Delete the character cache directories across all format subdirectories
    static const char* formatDirs[] = {"H264_Green", "H264_Blue", "H264_Custom", "ProRes"};
    std::error_code ec;
    for (const auto& fmtName : formatDirs) {
        auto charCacheDir = m_cacheDir / fmtName / characterName;
        if (fs::exists(charCacheDir, ec)) {
            fs::remove_all(charCacheDir, ec);
            if (!ec)
                spdlog::info("AnimCache: deleted cache dir '{}' for '{}'",
                             fmtName, characterName);
            else
                spdlog::warn("AnimCache: failed to delete cache dir '{}': {}",
                             pathToUtf8(charCacheDir), ec.message());
        }
    }

    spdlog::info("AnimCache: removed {} cache entries for '{}'",
                 keysToRemove.size(), characterName);
}

void AnimationVideoCache::removeAllForCharacterOutfit(const std::string& characterName,
                                                      const std::string& outfit)
{
    std::lock_guard lock(m_mutex);
    ++m_inventoryRevision;

    // Mark this outfit as being deleted so any in-flight worker thread
    // that completes a render AFTER this point will discard the result
    // instead of re-adding it to m_entries.
    std::string outfitKey = characterName + "|" + outfit;
    m_deletingOutfits.insert(outfitKey);

    // Collect keys to remove (only this character/outfit pair)
    std::vector<std::string> keysToRemove;
    for (const auto& [key, entry] : m_entries) {
        if (entry.characterName == characterName && entry.outfit == outfit)
            keysToRemove.push_back(key);
    }

    // Release media handles and erase entries
    for (const auto& key : keysToRemove) {
        auto it = m_entries.find(key);
        if (it == m_entries.end()) continue;
        if (m_mediaPool && it->second.mediaHandle != 0)
            m_mediaPool->release(it->second.mediaHandle);
        m_entries.erase(it);
    }

    // Drop any queued (not yet dequeued) render jobs for this
    // character/outfit.  Pending keys for jobs already dequeued by a
    // worker are deliberately LEFT in place — the worker erases its key
    // on completion, and the guard-cleanup checks below and in the
    // worker rely on those keys to detect in-flight renders.
    for (auto it = m_jobQueue.begin(); it != m_jobQueue.end(); ) {
        if (it->charName == characterName && it->outfit == outfit) {
            const std::string cacheAnimName =
                it->isTalking ? (it->animName + "_talk") : it->animName;
            m_pendingKeys.erase(makeKey(characterName, outfit, cacheAnimName));
            it = m_jobQueue.erase(it);
        } else {
            ++it;
        }
    }

    // Delete the outfit subdirectory across all format subdirectories.
    // Does NOT touch assets/characters/<character>/ — Spine / Live2D source
    // files remain intact.
    static const char* formatDirs[] = {"H264_Green", "H264_Blue", "H264_Custom", "ProRes"};
    std::error_code ec;
    for (const auto& fmtName : formatDirs) {
        auto outfitCacheDir = m_cacheDir / fmtName / characterName / outfit;
        if (fs::exists(outfitCacheDir, ec)) {
            fs::remove_all(outfitCacheDir, ec);
            if (!ec)
                spdlog::info("AnimCache: deleted outfit cache dir for '{}' / '{}' in '{}'",
                             characterName, outfit, fmtName);
            else
                spdlog::warn("AnimCache: failed to delete outfit cache dir '{}': {}",
                             pathToUtf8(outfitCacheDir), ec.message());
        }
    }

    // If no in-flight renders remain for this outfit, we can safely
    // remove the deletion guard.  If a render IS in-flight (already
    // dequeued by the worker), the worker will check m_deletingOutfits
    // and clean up after itself.
    {
        std::string prefix = outfitKey + "|";
        bool hasInFlight = false;
        for (const auto& pk : m_pendingKeys) {
            if (pk.compare(0, prefix.size(), prefix) == 0) {
                hasInFlight = true;
                break;
            }
        }
        if (!hasInFlight)
            m_deletingOutfits.erase(outfitKey);
    }

    spdlog::info("AnimCache: removed {} cache entries for '{}' / '{}'",
                 keysToRemove.size(), characterName, outfit);
}

void AnimationVideoCache::recheckStaleness()
{
    std::unordered_map<std::string, fs::file_time_type> inputs;
    {
        std::lock_guard lock(m_mutex);
        for (const auto& [key, entry] : m_entries)
            inputs.emplace(entry.characterName + "|" + entry.outfit, fs::file_time_type::min());
    }
    // Resolve all pages once per outfit, outside the lock.
    for (auto& [id, newest] : inputs) {
        const auto split = id.find('|');
        const auto dir = utf8ToPath(m_assetsDir) / "characters" /
            utf8ToPath(id.substr(0, split)) / utf8ToPath(id.substr(split + 1));
        std::error_code ec;
        bool skeleton = false, atlas = false;
        fs::directory_iterator it(dir, ec);
        for (; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            auto ext = pathToUtf8(it->path().extension());
            std::transform(ext.begin(), ext.end(), ext.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (ext == ".skel") skeleton = true;
            else if (ext == ".atlas") atlas = true;
            else if (ext != ".png") continue;
            const auto modified = it->last_write_time(ec);
            if (!ec) newest = std::max(newest, modified);
        }
        if (ec || !skeleton || !atlas) newest = fs::file_time_type::min();
    }
    std::lock_guard lock(m_mutex);
    for (auto it = m_entries.begin(); it != m_entries.end();) {
        const auto& entry = it->second;
        const auto found = inputs.find(entry.characterName + "|" + entry.outfit);
        if (found == inputs.end() || found->second <= entry.skelModTime
            || !m_pendingKeys.insert(it->first).second) {
            ++it;
            continue;
        }
        auto animation = entry.animationName;
        const bool talking = animation.size() > 5 && animation.ends_with("_talk");
        if (talking) animation.resize(animation.size() - 5);
        m_jobQueue.push_back({entry.characterName, entry.outfit, animation, talking});
        if (m_mediaPool && entry.mediaHandle) m_mediaPool->release(entry.mediaHandle);
        it = m_entries.erase(it);
        ++m_inventoryRevision;
    }
    if (!m_jobQueue.empty()) {
        if (m_workerThreads.empty()) addWorkerThread();
        m_jobCv.notify_all();
    }
}

void AnimationVideoCache::migrateToProRes()
{
    std::lock_guard lock(m_mutex);
    ++m_inventoryRevision;

    std::vector<std::string> keysToMigrate;

    for (const auto& [key, entry] : m_entries) {
        if (entry.videoPath.extension() == ".mp4") {
            keysToMigrate.push_back(key);
        }
    }

    if (keysToMigrate.empty()) {
        spdlog::info("AnimCache: no legacy .mp4 files to migrate");
        return;
    }

    spdlog::info("AnimCache: migrating {} HEVC .mp4 cache files to ProRes 4444 .mov",
                 keysToMigrate.size());

    for (const auto& key : keysToMigrate) {
        auto it = m_entries.find(key);
        if (it == m_entries.end()) continue;

        auto& entry = it->second;

        // Save info for re-render
        std::string charName = entry.characterName;
        std::string outfit   = entry.outfit;
        std::string animName = entry.animationName;

        // Detect _talk suffix: cache stores talking variants as "anim_talk"
        // but the actual Spine animation is just "anim" with isTalking=true.
        bool isTalking = false;
        if (animName.size() > 5 && animName.substr(animName.size() - 5) == "_talk") {
            animName = animName.substr(0, animName.size() - 5);
            isTalking = true;
        }

        // Don't delete the .mp4 file yet — only remove it after the .mov
        // re-render succeeds.  The completion callback handles cleanup.
        // For now, remove the entry from m_entries so a new .mov entry
        // can be created on successful render.
        std::filesystem::path mp4Path = entry.videoPath;

        // Release media handle
        if (m_mediaPool && entry.mediaHandle != 0) {
            m_mediaPool->release(entry.mediaHandle);
        }

        m_entries.erase(it);

        // Queue re-render (will produce .mov ProRes now)
        std::string cacheAnimName = isTalking ? (animName + "_talk") : animName;
        std::string reKey = makeKey(charName, outfit, cacheAnimName);
        if (m_pendingKeys.count(reKey) == 0) {
            m_pendingKeys.insert(reKey);
            m_jobQueue.push_back({charName, outfit, animName, isTalking});
        }
    }

    // Ensure worker thread pool is running (1 worker: GPU session limits)
    if (!m_jobQueue.empty() && m_workerThreads.empty())
        addWorkerThread();

    // Notify workers
    m_jobCv.notify_all();
}

} // namespace rt

#endif // ROUNDTABLE_HAS_SPINE
