/*
 * MediaPoolPrefetchLoop.cpp — Loop pre-decode logic extracted from
 * MediaPoolPrefetch.cpp.
 *
 * Contains: loopPreDecodeDispatcher(), startLoopPreDecode(),
 * loopPreDecodeWorker().
 */

#include "MediaPool.h"
#include "MediaPoolPrefetchInternal.h"
#include "PathUtils.h"
#include "decode/ConvertDecodedFrame.h"
#include "decode/FrameLabel.h"
#include "cache/FrameContentBounds.h"

#include <spdlog/spdlog.h>
#include <cstring>
#include <chrono>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

#ifdef ROUNDTABLE_HAS_FFMPEG
extern "C" {
#include <libswscale/swscale.h>
#include <libavutil/pixfmt.h>
}
#endif

namespace rt {

void MediaPool::startLoopPreDecode(MediaHandle handle, ResolutionTier tier,
                                   int64_t priority, int64_t startFrameHint)
{
    std::filesystem::path path;
    VideoStreamInfo info;
    bool packed = false;
    std::shared_ptr<MediaRevision> revision;
    {
        std::lock_guard lock(m_mutex);
        auto* entry = findEntry(handle);
        if (!entry) return;
        revision = entry->revision;
        path   = entry->path;
        info   = entry->info;
        packed = entry->packedAlpha;
    }

    // Skip clips too long to be a meaningful loop.
    if (info.frameCount > LOOP_PREDECODE_MAX_FRAMES) {
        spdlog::info("[PERF] Loop pre-decode: SKIP handle={} '{}' ({} frames > cap {})",
                     handle, pathToUtf8(path.filename()),
                     info.frameCount, LOOP_PREDECODE_MAX_FRAMES);
        return;
    }

    // Skip codecs that decode catastrophically slowly in SW (ProRes, DNxHD).
    {
        const std::string& cn = info.codecName;
        if (cn == "prores" || cn == "prores_ks" || cn == "prores_aw" ||
            cn == "dnxhd"  || cn == "dnxhr") {
            spdlog::info("[PERF] Loop pre-decode: SKIP handle={} '{}' (codec={} too slow for SW pre-decode)",
                         handle, pathToUtf8(path.filename()), cn);
            return;
        }
    }

    {
        std::lock_guard lock(m_loopPreDecodeMutex);
        if (!revision->current.load() || m_loopPreDecodeActive.count(handle) ||
            m_loopPreDecodeDone.count(handle))
            return;

        m_loopPreDecodeActive.insert(handle);
        LoopPreDecodeTask task;
        task.revision = revision;
        task.priority    = priority;
        task.seq         = ++m_loopPreDecodeSeq;
        task.handle      = handle;
        task.path        = path;
        task.info        = info;
        task.packedAlpha = packed;
        task.tier        = tier;
        task.startFrameHint = startFrameHint;
        m_loopPreDecodeQueue.push(std::move(task));
    }
    m_loopPreDecodeCv.notify_one();

    spdlog::info("[PERF] Loop pre-decode: enqueued handle={} '{}' ({} frames, priority={})",
                 handle, pathToUtf8(path.filename()), info.frameCount, priority);
}

void MediaPool::loopPreDecodeDispatcher(std::stop_token stop)
{
#ifdef _WIN32
    // Background work — never preempt playback/composite/prefetch threads.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    for (;;) {
        LoopPreDecodeTask task;
        {
            std::unique_lock lock(m_loopPreDecodeMutex);
            m_loopPreDecodeCv.wait(lock, stop, [this] { return !m_loopPreDecodeQueue.empty(); });
            // Queued tasks are dropped on stop: each would open a decoder
            // (~100+ ms for NVDEC) only to bail at its first frame, because
            // stopPrefetchThread() has already cleared m_prefetchRunning.
            if (stop.stop_requested())
                return;
            task = m_loopPreDecodeQueue.top();
            m_loopPreDecodeQueue.pop();
        }

        spdlog::info("[PERF] Loop pre-decode: handle={} '{}' starting decode (priority={})",
                     task.handle, pathToUtf8(task.path.filename()), task.priority);
        loopPreDecodeWorker(task.handle, std::move(task.path), task.info,
                            task.packedAlpha, task.tier, task.startFrameHint, task.revision);
    }
}

void MediaPool::loopPreDecodeWorker(
    MediaHandle handle, std::filesystem::path path,
    VideoStreamInfo info, bool packedAlpha, ResolutionTier tier,
    int64_t startFrameHint, std::shared_ptr<MediaRevision> revision)
{
    if (!revision->current.load()) return;
    auto t0 = std::chrono::high_resolution_clock::now();

    // Use hardware decode (NVDEC) when available.  The RTX 4090 supports
    // 5+ concurrent NVDEC sessions; the 4 prefetch workers + loop workers
    // stay well within that budget.  FFmpeg auto-falls back to software
    // if the session limit is hit, so there is zero crash risk.
    VideoDecoder decoder;
    if (!decoder.open(path, /*forceSoftware=*/false, /*maxThreads=*/2)) {
        spdlog::warn("Loop pre-decode: failed to open decoder for handle={} '{}'",
                     handle, pathToUtf8(path.filename()));
        std::lock_guard lock(m_loopPreDecodeMutex);
        if (!revision->current.load()) return;
        m_loopPreDecodeActive.erase(handle);
        return;
    }

    if (revision->needsProbe.load()) {
        info = decoder.info();
        packedAlpha = info.packedAlpha;
        acceptFreshProbe(handle, revision, info);
    }
    const int64_t frameCount = info.frameCount;
    // Stop 2 frames before EOF to avoid inaccurate container metadata.
    const int64_t safeFrameCount = std::max<int64_t>(1, frameCount - 2);
    int64_t decoded_count = 0;
    int64_t skipped_count = 0;
    int consecutive_failures = 0;
    const int MAX_CONSECUTIVE_FAILURES = 3;

    // Start at this file's playhead (wrapped to the loop) so playback doesn't
    // wait for frame 0. It was read from the pool-wide playhead, i.e. from
    // whichever file was requested last. Before any request for this file,
    // the caller's hint (the frame its nearest use shows) stands in.
    int64_t startFrame = 0;
    {
        int64_t ph = startFrameHint;
        {
            std::lock_guard lock(m_prefetchMutex);
            const auto it = m_handlePlayheadFrame.find(handle);
            if (it != m_handlePlayheadFrame.end()) ph = it->second;
        }
        if (frameCount > 1) {
            startFrame = ((ph % frameCount) + frameCount) % frameCount;
        }
    }
    if (startFrame > 0 && info.fps > 0.0) {
        decoder.seek(static_cast<double>(startFrame) / info.fps, SeekMode::Precise);
    } else {
        decoder.seek(0.0, SeekMode::Precise);
    }
    // Pictures are labelled f by counting from a precise seek. Each one is
    // checked against its timestamp (see decodePrefetchFrame): off right
    // after a seek means this file's timestamps can't be checked; off later
    // means the count slipped, so re-seek to f.
    bool timestampsUnreliable = info.isVFR || frameCount <= 1 || !(info.fps > 0.0);
    bool justSeeked = true;

    // Caller-owned sws cache slot for the shared conversion core (freed at
    // the end of this function).
    void* swsCtx = nullptr;
    int swsSrcW = 0, swsSrcH = 0, swsSrcFmt = -1;
    int swsDstW = 0, swsDstH = 0;

    for (int64_t fi = 0; fi < safeFrameCount; ++fi) {
        if (!revision->current.load()) break;
        const int64_t f = (startFrame + fi) % std::max<int64_t>(1, frameCount);
        if (!m_prefetchRunning) break;

        // Yield to playback during interactive periods.
        while (isInteractivePlaybackActive(m_interactivePlaybackUntilMs)) {
            if (!m_prefetchRunning) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        if (!m_prefetchRunning) break;

        // Re-seek on wraparound transition.
        if (fi > 0 && f == 0 && startFrame > 0) {
            decoder.seek(0.0, SeekMode::Precise);
            justSeeked = true;
        }

        if (m_cache->contains(handle, f, tier)) {
            ++skipped_count;
            DecodedFrame discard;
            decoder.decodeNext(discard);
            justSeeked = false;
            continue;
        }

        DecodedFrame raw;
        if (!decoder.decodeNext(raw)) {
            spdlog::debug("Loop pre-decode: decode failed at frame {} for handle={}",
                          f, handle);
            ++skipped_count;
            if (++consecutive_failures >= MAX_CONSECUTIVE_FAILURES) {
                spdlog::debug("Loop pre-decode: {} consecutive failures at EOF, stopping for handle={}",
                              consecutive_failures, handle);
                break;
            }
            continue;
        }
        consecutive_failures = 0;

        if (!timestampsUnreliable && raw.pts != kNoPts &&
            !timestampMatchesFrame(raw.timestamp, f, info.fps)) {
            bool reseekFailed = false;
            if (!justSeeked) {
                m_perf.labelReseeks.fetch_add(1, std::memory_order_relaxed);
                spdlog::warn("[FRAME-LABEL] Loop pre-decode handle={}: frame {} "
                             "gave a picture at {:.4f}s - re-seeking",
                             handle, f, raw.timestamp);
                reseekFailed =
                    !decoder.seek(static_cast<double>(f) / info.fps, SeekMode::Precise) ||
                    !decoder.decodeNext(raw);
            }
            if (reseekFailed) {
                ++skipped_count;
                justSeeked = false;
                continue;
            }
            if (raw.pts != kNoPts &&
                !timestampMatchesFrame(raw.timestamp, f, info.fps)) {
                timestampsUnreliable = true;
                m_perf.labelMismatches.fetch_add(1, std::memory_order_relaxed);
                spdlog::warn("[FRAME-LABEL] Loop pre-decode handle={} '{}': seek to "
                             "frame {} gave a picture at {:.4f}s - not checking "
                             "this file's timestamps",
                             handle, pathToUtf8(path.filename()), f, raw.timestamp);
            }
        }
        justSeeked = false;

        if (raw.isHardware) {
            DecodedFrame cpuFrame;
            if (!decoder.transferHardwareFrame(raw, cpuFrame)) continue;
            raw = std::move(cpuFrame);
        }

        if (!raw.data[0] || raw.width == 0 || raw.height == 0) continue;

        auto cached = std::make_shared<CachedFrame>();
        cached->mediaId     = handle;
        cached->frameNumber = f;
        cached->width       = raw.width;
        cached->height      = raw.height;
        cached->tier        = tier;
        cached->isKeyframe  = raw.isKeyframe;
        cached->timestamp   = raw.timestamp;
        cached->pinned      = (info.frameCount <= 1);
        cached->isLoopFrame = true;
        cached->origin      = ConverterOrigin::CpuLoop;

#ifdef ROUNDTABLE_HAS_FFMPEG
        const AVPixelFormat srcFmt =
            static_cast<AVPixelFormat>(resolveDecodedAvFormat(raw));

        const int w = static_cast<int>(raw.width);
        const int h = static_cast<int>(raw.height);

        const auto tierSize = resolutionTierDimensions(w, h, tier);
        const int dW = tierSize.width;
        const int dH = tierSize.height;

        // Shared CPU conversion core (sws cache lives in the locals above;
        // BT.709 pinning, alpha-RGB clear and GREEN chroma key included).
        if (!convertDecodedToBgra(
                raw, static_cast<int>(srcFmt), dW, dH,
                info, path,
                SwsCacheRef{swsCtx, swsSrcW, swsSrcH, swsSrcFmt,
                            swsDstW, swsDstH},
                /*pool=*/nullptr, *cached))
        {
            continue;   // sws_getContext failed — skip this frame
        }
#endif

        if (cached->pinned && !cached->pixels.empty())
            computeBgraContentBounds(*cached);
        if (!revision->publish([&] {
            m_cache->put(cached);
            if (m_diskCache) m_diskCache->putAsync(cached);
        })) break;
        m_perf.prefetchDeliveries.fetch_add(1, std::memory_order_relaxed);
        ++decoded_count;

        if (decoded_count % 50 == 0) {
            spdlog::info("[PERF] Loop pre-decode: handle={} progress {}/{} frames",
                         handle, f + 1, frameCount);
        }
    }

    if (swsCtx) sws_freeContext(static_cast<SwsContext*>(swsCtx));

    auto t1 = std::chrono::high_resolution_clock::now();
    double totalMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    spdlog::info("[PERF] Loop pre-decode DONE: handle={} '{}' decoded={} skipped={} "
                 "total={:.0f}ms ({:.1f}ms/frame)",
                 handle, pathToUtf8(path.filename()),
                 decoded_count, skipped_count, totalMs,
                 decoded_count > 0 ? totalMs / decoded_count : 0.0);

    m_cache->removePlayhead(handle);

    {
        std::lock_guard lock(m_loopPreDecodeMutex);
        if (!revision->current.load()) return;
        m_loopPreDecodeActive.erase(handle);
        m_loopPreDecodeDone.insert(handle);
    }
}

// ═════════════════════════════════════════════════════════════════════════════

} // namespace rt
