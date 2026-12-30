/*
 * MediaPoolFrame.cpp — Frame access (getFrame, tryGetFrame) for MediaPool.
 * Extracted from MediaPool.cpp for maintainability.
 */

#include "MediaPool.h"
#include "MediaPoolPrefetchInternal.h"
#include "MediaPoolPrefetchGpu.h"
#include "playback/FrameFallbackPolicy.h"
#include "ExportStageTimes.h"

#include <cstring>
#include <algorithm>
#include <chrono>
#include <spdlog/spdlog.h>

#include "GpuContext.h"

#include <volk.h>

#ifdef ROUNDTABLE_HAS_FFMPEG
extern "C" {
#include <libswscale/swscale.h>
#include <libavutil/pixfmt.h>
}
#endif

namespace rt {

// ─── Scrub decoder management ───────────────────────────────────────────────

namespace {

/// Open the scrub decoder; call with the slot's mutex held.
void openScrubDecoder(PrefetchDecoderState& state, MediaHandle handle,
                      const std::filesystem::path& path,
                      const VideoStreamInfo& info)
{
    state.decoder = std::make_unique<VideoDecoder>();
    // forceSoftware=false (use NVDEC if available): on H.264 NVDEC decodes
    // ~5–10× faster per frame than 2-thread software, which is what cold
    // scrubbing actually pays per position (keyframe seek + GOP forward).
    // The trade is one 500–650 ms NVDEC init the first time this clip is
    // scrubbed; every scrub after that is dramatically faster, instead of
    // every scrub paying SW GOP cost forever. VideoDecoder::open falls
    // back to software automatically if NVDEC/D3D11VA/QSV are all unavailable.
    // sliceOnlyThreading=true is retained for the SW fallback path —
    // FF_THREAD_FRAME causes H.264 reference frame corruption after
    // avcodec_flush_buffers, producing distorted multi-copy artifacts.
    const int threads = info.allIntra ? allIntraDecodeThreads() : 2;
    if (!state.decoder->open(path, /*forceSoftware=*/false, threads, /*sliceOnlyThreading=*/true)) {
        spdlog::warn("MediaPool: scrub decoder open failed for handle={}", handle);
        state.decoder.reset();
    }
    state.lastDecodedFrame = -1;
    // One request at a time: the YUV→BGRA convert may use every core.
    state.swsThreads = 0;
}

/// Open an export decoder; call with the slot's mutex held. Export decodes
/// one sequential full-quality stream per source, so a software decode
/// (ProRes, DNxHR, 10-bit or 4:2:2 H.264, alpha formats) runs on frame
/// threads instead of the scrub decoder's two slice threads, which on a
/// single-slice H.264 stream amount to one core. Frame threads and
/// avcodec_flush_buffers corrupted H.264 references in the past (see
/// openScrubDecoder), so decodePrefetchFrame reopens this decoder rather
/// than flushing it whenever it must seek. Hardware decoders ignore the
/// thread settings.
/// ProRes and DNxHR spread over slice threads just as well, which needs less
/// memory; decodePrefetchFrame works one picture ahead for those instead.
void openExportDecoder(PrefetchDecoderState& state, MediaHandle handle,
                       const std::filesystem::path& path,
                       const VideoStreamInfo& info,
                       std::shared_ptr<PictureMemory> pictureMemory)
{
    state.frameThreaded = !info.sliceParallel;
    const int threads = state.frameThreaded ? exportDecodeThreads()
                                            : allIntraDecodeThreads();
    state.decoder = std::make_unique<VideoDecoder>();
    state.decoder->setPictureMemory(std::move(pictureMemory));
    if (!state.decoder->open(path, /*forceSoftware=*/false, threads,
                             /*sliceOnlyThreading=*/!state.frameThreaded)) {
        spdlog::warn("MediaPool: export decoder open failed for handle={}", handle);
        state.decoder.reset();
    }
    state.lastDecodedFrame = -1;
    state.swsThreads = 0;
    state.exportDecoder = true;
    state.frameThreadPolicy = {};
}

} // namespace

std::shared_ptr<ScrubDecoderSlot> MediaPool::getScrubDecoder(MediaHandle handle)
{
    std::lock_guard mapLock(m_scrubDecodersMutex);
    auto& stored = m_scrubDecoders[handle];
    if (!stored)
        stored = std::make_shared<ScrubDecoderSlot>();
    return stored;
}

std::shared_ptr<ScrubDecoderSlot> MediaPool::getExportDecoder(MediaHandle handle)
{
    std::shared_ptr<ScrubDecoderSlot> evicted;
    std::shared_ptr<ScrubDecoderSlot> slot;
    {
        std::lock_guard mapLock(m_exportDecodersMutex);
        auto& stored = m_exportDecoders[handle];
        if (!stored)
            stored = std::make_shared<ScrubDecoderSlot>();
        slot = stored;

        auto& recency = m_exportDecoderRecency;
        recency.erase(std::remove(recency.begin(), recency.end(), handle),
                      recency.end());
        recency.push_back(handle);
        if (recency.size() > kMaxExportDecoders) {
            const MediaHandle oldest = recency.front();
            recency.erase(recency.begin());
            auto victim = m_exportDecoders.find(oldest);
            if (victim != m_exportDecoders.end()) {
                evicted = std::move(victim->second);
                m_exportDecoders.erase(victim);
            }
        }
    }
    if (evicted) {
        std::lock_guard stateLock(evicted->mutex);
        retireSlotLocked(*evicted);
    }
    return slot;
}

// ─── getFrame (blocking + scrub path) ───────────────────────────────────────

std::shared_ptr<CachedFrame> MediaPool::getFrame(
    MediaHandle handle, int64_t frameNumber, ResolutionTier tier, bool scrubMode,
    bool forceExact, bool gpuConvert)
{
    auto perfGetT0 = std::chrono::high_resolution_clock::now();
    m_perf.totalRequests.fetch_add(1, std::memory_order_relaxed);

    // Periodic perf report (every ~2 seconds at 30fps = every 60 frames)
    {
        static std::atomic<int> s_reportCounter{0};
        if (++s_reportCounter % 60 == 0) {
            logPerfReport();
        }
    }

    if (!scrubMode)
        extendInteractivePlaybackWindow(m_interactivePlaybackUntilMs);

    // Defense-in-depth: clamp frame number to valid range.
    // Callers should do this, but a stale or miscalculated frame number
    // beyond the video's frame count causes a guaranteed decode failure
    // (grey/static output) and wastes 50-100ms on a futile seek.
    std::shared_ptr<MediaRevision> revision;
    bool singleFrameMedia = false;
    // Reading a whole picture back from disk takes as long as decoding one
    // that needs no other, so those are not stored: 33 MB for each in 4K.
    bool storeOnDisk = m_diskCache != nullptr;
    {
        std::lock_guard lock(m_mutex);
        auto* entry = findEntry(handle);
        if (entry) {
            revision = entry->revision;
            if (!revision->current.load()) return {};
            singleFrameMedia =
                entry->info.duration <= 0.0 || entry->info.frameCount <= 1;
            storeOnDisk = storeOnDisk && !entry->info.allIntra;
            if (entry->info.frameCount > 1 &&
                frameNumber >= entry->info.frameCount) {
                frameNumber = entry->info.frameCount - 1;
            }
        }
    }
    if (frameNumber < 0) frameNumber = 0;

    // ── Seek-discontinuity detection ─────────────────────────────────────
    // Keep last-good only for a short sequential-playback miss.  A distant
    // forward seek is just as discontinuous as a backward seek: returning a
    // frame from the old position lets the compositor cache old pixels under
    // the new timeline tick.
    {
        // Scaled by playback speed: at 24x one displayed frame is 12+
        // source frames, so a fixed distance blanked fast clips.
        const int64_t maxDistance = playbackFallbackDistance(handle);
        std::lock_guard lg(m_lastGoodMtx);
        auto it = m_lastGoodFrame.find(handle);
        if (it != m_lastGoodFrame.end() && it->second) {
            int64_t delta = frameNumber - it->second->frameNumber;
            if (delta < -1 ||
                !isNearbyPlaybackFrame(frameNumber, it->second->frameNumber,
                                       maxDistance)) {
                m_lastGoodFrame.erase(it);
            }
        }
    }

    // Tell the cache where playback is so eviction protects future frames
    if (!scrubMode) {
        m_cache->setPlayhead(handle, frameNumber);
        notePlaybackRequest(handle, frameNumber);
    }

    // First check cache (no decoder lock needed).
    // forceExact (export) MUST bypass the shared playback cache: it can hold
    // frames filled approximately by prefetch workers (their seek path matches
    // frames by timestamp) or produced under NVDEC contention, which surface
    // as the "random 1-frame old/frozen" glitch in exports.  Export decodes
    // the exact frame in isolation below instead.
    std::shared_ptr<CachedFrame> cached;
    if (!forceExact)
        cached = m_cache->get(handle, frameNumber, tier);
    if (cached) {
        m_perf.cacheHits.fetch_add(1, std::memory_order_relaxed);
        static int s_hitLog = 0;
        if (++s_hitLog % 120 == 0) {
            auto stats = m_cache->stats();
            spdlog::info("[PERF] FrameCache stats: {} entries, {:.0f}MB used / {:.0f}MB cap, hit={:.1f}% "
                         "(handle={} frame={} tier={})",
                         stats.frameCount,
                         stats.memoryUsed / 1048576.0,
                         stats.memoryCapacity / 1048576.0,
                         stats.hitRate() * 100.0,
                         handle, frameNumber, static_cast<int>(tier));
        }
        // Update last-good-frame for playback stale-frame fallback
        if (!scrubMode) {
            std::lock_guard lg(m_lastGoodMtx);
            if (revision && !revision->current.load()) return {};
            m_lastGoodFrame[handle] = cached;
        }
        return cached;
    }

    // ── Disk cache check (second-level persistent cache) ─────────────
    // ~2-3 ms on NVMe SSD vs 10-100 ms re-decode.  Skipped for forceExact
    // (export) — same isolation rationale as the RAM cache above.
    // Also skipped during playback (!scrubMode): this runs on FrameProducer,
    // and a full-res BGRA read measured ~52 ms every ~13 frames in
    // perf_log.txt 2026-09-26 ([RESOLVE-SLOW] handle=20).  Playback takes
    // the non-blocking nearby/last-good path below while prefetch decodes.
    if (scrubMode && !forceExact && m_diskCache) {
        cached = m_diskCache->get(handle, frameNumber, tier);
        if (cached) {
            if (!revision || !revision->publish([&] { m_cache->put(cached); })) return {};
            m_perf.cacheHits.fetch_add(1, std::memory_order_relaxed);
            if (!scrubMode) {
                std::lock_guard lg(m_lastGoodMtx);
                if (revision && !revision->current.load()) return {};
                m_lastGoodFrame[handle] = cached;
            }
            return cached;
        }
    }


    // ── Frame-drop fallback (scrub AND playback) ────────────────────────
    // If the exact frame isn't cached, accept the nearest cached frame
    // within a small window.  During playback this is "frame dropping" —
    // the display shows a slightly stale frame while the prefetch thread
    // catches up.  This keeps the UI thread unblocked and is exactly what
    // Premiere Pro does for smooth playback.
    //
    // Search radius: ±4 for scrub, ±5 for playback (wider to absorb
    // prefetch lag and keep the compositor moving without blocking).
    // Also try the other resolution tier since the
    // prefetch thread may have filled a different tier.
    //
    // Export (forceExact) must NEVER accept a neighbor — returning the
    // previous frame for a missed exact frame is precisely the
    // duplication/stutter bug.  Skip straight to the blocking, frame-
    // accurate inline decode below.
    // A single-frame source has no legitimate nearby-frame fallback. It also
    // must not borrow a different tier while the monitor is settling: produce
    // and cache the requested still once instead.
    if (!forceExact && !singleFrameMedia) {
        const int64_t searchRadius = scrubMode ? 15 : 5;
        for (int64_t delta = 1; delta <= searchRadius; ++delta) {
            cached = m_cache->getNoPromote(handle, frameNumber - delta, tier);
            if (cached) {
                m_perf.nearbyHits.fetch_add(1, std::memory_order_relaxed);
                // Piggyback prefetch so the target frame is decoded soon
                schedulePrefetch(handle, frameNumber, perfProfile().prefetchAheadFrames, /*urgent=*/true, tier);
                if (!scrubMode) {
                    std::lock_guard lg(m_lastGoodMtx);
                    if (revision && !revision->current.load()) return {};
                    m_lastGoodFrame[handle] = cached;
                }
                return cached;
            }
            cached = m_cache->getNoPromote(handle, frameNumber + delta, tier);
            if (cached) {
                m_perf.nearbyHits.fetch_add(1, std::memory_order_relaxed);
                if (!scrubMode) {
                    std::lock_guard lg(m_lastGoodMtx);
                    if (revision && !revision->current.load()) return {};
                    m_lastGoodFrame[handle] = cached;
                }
                return cached;
            }
        }
        // Also try the opposite resolution tier as last resort.
        // Only accept a higher-or-equal tier — downgrading (Full→Half)
        // produces blurry output when composited at the full viewport
        // resolution (export path).  Upgrading (Half→Full) is always
        // safe: the frame is sharper than requested.
        ResolutionTier altTier;
        if (tier == ResolutionTier::Half) {
            altTier = ResolutionTier::Full;
        } else {
            // tier is Full or Quarter — don't downgrade to Half/Quarter
            // respectively.  Fall through to the blocking decode path
            // instead of returning a blurry fallback.
            altTier = tier;  // no downgrade
        }
        if (altTier != tier) {
            cached = m_cache->getNoPromote(handle, frameNumber, altTier);
            if (cached) {
                m_perf.nearbyHits.fetch_add(1, std::memory_order_relaxed);
                // Schedule prefetch for the REQUESTED tier so the next settle
                // cycle gets the correct resolution instead of the fallback.
                // Without this, the caller (resolveMediaFrame) may accept the
                // wrong-tier frame and composite it at full viewport → blurry.
                schedulePrefetch(handle, frameNumber, 1, /*urgent=*/true, tier);
                if (!scrubMode) {
                    std::lock_guard lg(m_lastGoodMtx);
                    if (revision && !revision->current.load()) return {};
                    m_lastGoodFrame[handle] = cached;
                }
                return cached;
            }
        }
        for (int64_t delta = 1; delta <= 2; ++delta) {
            cached = m_cache->getNoPromote(handle, frameNumber - delta, altTier);
            if (cached) {
                m_perf.nearbyHits.fetch_add(1, std::memory_order_relaxed);
                if (!scrubMode) {
                    std::lock_guard lg(m_lastGoodMtx);
                    if (revision && !revision->current.load()) return {};
                    m_lastGoodFrame[handle] = cached;
                }
                return cached;
            }
        }
    }

    // ── Playback cache-miss path ─────────────────────────────────────────
    // Schedule urgent prefetch so background workers decode this frame and
    // upcoming ones.  During playback, we NEVER block the render thread
    // with inline decode — matching Premiere Pro's architecture where the
    // composition thread never calls into the decoder.
    //
    // Changed: Previously fell through to inline decode for first-access
    // (no stale frame).  Now returns nullptr unconditionally during playback
    // and lets the compositor show the last good composite or a black layer
    // for 1-2 frames while prefetch workers fill the cache.  This eliminates
    // the 30-300ms stalls that caused visible judder on long-GOP codecs.
    // forceExact (export) skips this non-blocking stale-return path and
    // falls through to the blocking exact decode below — even when called
    // with scrubMode=false — so the encoder always gets the real frame.
    if (!scrubMode && !forceExact) {
        // Schedule aggressive prefetch: current frame + ahead
        schedulePrefetch(handle, frameNumber, perfProfile().prefetchAheadFrames, /*urgent=*/true, tier);

        // Try to return last-good-frame (stale but visible)
        std::shared_ptr<CachedFrame> stale;
        {
            std::lock_guard lg(m_lastGoodMtx);
            auto it = m_lastGoodFrame.find(handle);
            if (it != m_lastGoodFrame.end())
                stale = it->second;
        }
        if (stale) {
            m_perf.staleReturns.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<int> s_staleLog{0};
            if (++s_staleLog % 30 == 0) {
                spdlog::info("[PERF] getFrame STALE: handle={} wanted={} returning last-good "
                             "(prefetch scheduled)", handle, frameNumber);
            }
            return stale;
        }

        // No stale frame (first-ever access for this handle during playback).
        // Return nullptr — the compositor will show the last good composite
        // or a transparent layer.  Prefetch workers will fill this frame
        // within 1-3 callbacks (~30-100ms).  This is strictly better than
        // inline decode which blocks for 30-300ms and causes visible judder.
        m_perf.totalMisses.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> s_firstAccessLog{0};
        if (const int n = ++s_firstAccessLog; n <= 20 || n % 60 == 0) {
            spdlog::info("[PERF] getFrame: first access for handle={} frame={} "
                         "-> non-blocking miss (prefetch will fill)", handle, frameNumber);
        }
        return nullptr;
    }

    // ── Scrub cache-miss: schedule urgent prefetch + lock-free decode ────
    // Uses a dedicated scrub decoder (separate from the main entry decoder)
    // so we NEVER hold m_mutex during the decode.  This eliminates the
    // 60-150ms UI-thread stall that caused scrub jitter.
    //
    // forceExact (export) does NOT schedule prefetch: prefetch workers
    // contend with this exact decode for NVDEC sessions (the source of stale
    // surfaces) and would pollute the shared cache with frames export must
    // not read.  Export decodes purely sequentially via the scrub decoder.
    // The inline path below is already decoding the only frame a still has.
    // Queueing frame 0 here launches a second decoder for the same PNG.
    if (!forceExact && !singleFrameMedia)
        schedulePrefetch(handle, frameNumber, perfProfile().prefetchAheadFrames, /*urgent=*/true, tier);

    const InlineDecode purpose = !forceExact ? InlineDecode::Scrub
                               : gpuConvert  ? InlineDecode::ExportGpu
                                             : InlineDecode::Export;
    auto result = decodeInline(handle, revision, frameNumber, tier, purpose);
    if (!revision || !revision->current.load()) return {};
    // Don't publish export decodes into the shared caches — keep export
    // side-effect-free so it can't evict playback frames or feed the
    // DiskFrameCache writer queue (which would pin VRAM via lazyReadback).
    if (result && !forceExact) {
        if (!revision->publish([&] {
            m_cache->put(result);
            if (storeOnDisk) m_diskCache->putAsync(result);
        })) return {};
    }

    // Always-on decode timing (Release-visible)
    {
        auto perfGetT1 = std::chrono::high_resolution_clock::now();
        double ms = std::chrono::duration<double, std::milli>(perfGetT1 - perfGetT0).count();
        static std::atomic<int> s_missLog{0};
        if (++s_missLog % 30 == 0 || ms > 20.0) {
            spdlog::info("[PERF] getFrame CACHE MISS: handle={} frame={} tier={} -> {:.1f}ms (gpuReady={}, {}x{})",
                         handle, frameNumber, static_cast<int>(tier), ms,
                         result ? result->gpuReady : false,
                         result ? result->width : 0, result ? result->height : 0);
        }
    }

    // Update last-good-frame so future playback misses can return stale
    if (result && !scrubMode) {
        std::lock_guard lg(m_lastGoodMtx);
        if (revision && !revision->current.load()) return {};
        m_lastGoodFrame[handle] = result;
    }

    return result;
}

std::shared_ptr<CachedFrame> MediaPool::getDeepColorFrame(
    MediaHandle handle, int64_t frameNumber)
{
    std::shared_ptr<MediaRevision> revision;
    {
        std::lock_guard lock(m_mutex);
        const auto* entry = findEntry(handle);
        if (!entry) return nullptr;
        revision = entry->revision;
        if (entry->info.frameCount > 1)
            frameNumber = std::min(frameNumber, entry->info.frameCount - 1);
    }
    return decodeInline(handle, revision, std::max<int64_t>(frameNumber, 0),
                        ResolutionTier::Full, InlineDecode::ExportDeepColor);
}

std::shared_ptr<CachedFrame> MediaPool::decodeInline(
    MediaHandle handle, const std::shared_ptr<MediaRevision>& revision,
    int64_t frameNumber, ResolutionTier tier, InlineDecode purpose)
{
    m_perf.inlineDecodes.fetch_add(1, std::memory_order_relaxed);
    const bool forExport = purpose != InlineDecode::Scrub;
    const bool deepColor = purpose == InlineDecode::ExportDeepColor;

    // Brief lock: copy metadata needed to open/reuse the scrub decoder.
    std::filesystem::path filePath;
    VideoStreamInfo info{};
    bool packedAlpha = false;
    {
        std::lock_guard lock(m_mutex);
        auto* entry = findEntry(handle);
        if (!entry || !entry->decoder) return nullptr;
        filePath = entry->path;
        info = entry->info;
        packedAlpha = entry->packedAlpha;
    }
    // m_mutex released — decode is now lock-free.

    // Export decodes on its own slot (see m_exportDecoders).
    auto scrubSlot = forExport ? getExportDecoder(handle)
                               : getScrubDecoder(handle);

    // DecodedFrame plane pointers remain owned by VideoDecoder until its next
    // decode/seek. Keep this lock across decoding, hardware transfer, and
    // sws_scale so another render consumer cannot invalidate those planes or
    // concurrently enter the same cached SwsContext.
    std::unique_lock scrubLock(scrubSlot->mutex);
    if (scrubSlot->retired || !revision || !revision->current.load())
        return nullptr;
    // A repeated source frame (24p in a 30p sequence, slow motion, the two
    // neighbours Optical Flow reads): the decoder already sits past it, so
    // decoding it again means a keyframe seek and a decode forward. Export
    // decodes never reach the shared cache, so the slot keeps the newest few.
    if (forExport) {
        for (const auto& recent : scrubSlot->recentExactFrames)
            if (recent->frameNumber == frameNumber && recent->tier == tier &&
                recent->hasRgba16f() == deepColor)
                return recent;
    }
    // Opened here, under the lock the decode holds: a still image's decoder
    // is released right after its decode (live file replace), so a request
    // that queued behind that decode must reopen it, not fail.
    if (!scrubSlot->state.decoder) {
        if (forExport)
            openExportDecoder(scrubSlot->state, handle, filePath, info, m_pictureMemory);
        else
            openScrubDecoder(scrubSlot->state, handle, filePath, info);
    }
    if (!scrubSlot->state.decoder)
        return nullptr;
    auto& scrubState = scrubSlot->state;
    const bool freshProbe = revision->needsProbe.load();
    if (freshProbe) {
        info = scrubState.decoder->info();
        packedAlpha = info.packedAlpha;
    }

    // Build a PrefetchTask so we can reuse decodePrefetchFrame/convertDecodedToCache
    PrefetchTask scrubTask;
    scrubTask.handle = handle;
    scrubTask.filePath = filePath;
    scrubTask.frameNumber = frameNumber;
    scrubTask.tier = tier;
    scrubTask.fps = info.fps > 0 ? info.fps : 30.0;
    scrubTask.info = info;
    scrubTask.packedAlpha = packedAlpha;
    // Exact means "decode this requested frame now", not "ignore the
    // monitor's resolution selector". Full already maps to native source
    // dimensions; forcing a paused Half request to native mislabeled the
    // resulting texture as Half and collided with the real Half cache entry.
    scrubTask.exportFullRes = forExport && tier == ResolutionTier::Full;
    scrubTask.deepColor = deepColor;

    // Scrub decodes convert on the CPU: their cost is the decode itself, and
    // a GPU convert gained nothing there. Export with gpuConvert (a hardware
    // encoder) converts on the GPU, the prefetch workers' path: at export
    // sizes the CPU conversion was the larger half of each source frame's
    // cost. The export slot then waits for that GPU work before returning,
    // so nothing can read the texture before it is written (a GPU convert
    // without that wait once let export's first frame read a stale texture).
    std::shared_ptr<CachedFrame> result;
    if (forExport) {
        ExportStageTimer timer(exportStageTimes().exactDecodeUs);
        const bool gpuConvert = purpose != InlineDecode::Export;
        if (gpuConvert && !scrubSlot->exportGpu && GpuContext::get().isInitialized()) {
            auto gpu = std::make_shared<WorkerGpuState>();
            if (initWorkerGpuState(*gpu, "export decoder"))
                scrubSlot->exportGpu = std::move(gpu);
        }
        WorkerGpuState* gpu = gpuConvert ? scrubSlot->exportGpu.get() : nullptr;
        result = decodePrefetchFrame(scrubState, scrubTask, gpu);
        if (gpu)
            gpu->waitForPending();
    } else {
        result = decodePrefetchFrame(scrubState, scrubTask);
    }
    if (forExport && result) {
        // Nothing blends deep-colour frames, and each takes 8 bytes a pixel.
        auto& recent = scrubSlot->recentExactFrames;
        const size_t keep = deepColor ? 1 : ScrubDecoderSlot::kRecentExactFrames;
        while (recent.size() >= keep) recent.pop_front();
        recent.push_back(result);
    }
    scrubLock.unlock();
    if (freshProbe) acceptFreshProbe(handle, revision, info);
    return revision->current.load() ? result : nullptr;
}

std::shared_ptr<CachedFrame> MediaPool::peekExactFrame(
    MediaHandle handle, int64_t frameNumber, ResolutionTier tier)
{
    m_perf.totalRequests.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard lock(m_mutex);
        auto* entry = findEntry(handle);
        if (entry && entry->info.frameCount > 1 &&
            frameNumber >= entry->info.frameCount) {
            frameNumber = entry->info.frameCount - 1;
        }
    }
    if (frameNumber < 0) frameNumber = 0;

    m_cache->setPlayhead(handle, frameNumber);
    auto cached = m_cache->get(handle, frameNumber, tier);
    if (cached)
        m_perf.cacheHits.fetch_add(1, std::memory_order_relaxed);
    return cached;
}

// ─── tryGetFrame (non-blocking playback path) ───────────────────────────────

std::shared_ptr<CachedFrame> MediaPool::tryGetExactFrame(
    MediaHandle handle, int64_t frameNumber, ResolutionTier tier)
{
    m_perf.totalRequests.fetch_add(1, std::memory_order_relaxed);
    extendInteractivePlaybackWindow(m_interactivePlaybackUntilMs);

    // Match the public frame-access clamp without consulting or mutating the
    // last-good map. Temporal interpolation deliberately requests a lower
    // endpoint again after the upper endpoint was used on the prior display
    // tick; the normal anti-rewind path must not replace that lower frame.
    {
        std::lock_guard lock(m_mutex);
        auto* entry = findEntry(handle);
        if (entry && entry->info.frameCount > 1 &&
            frameNumber >= entry->info.frameCount) {
            frameNumber = entry->info.frameCount - 1;
        }
    }
    if (frameNumber < 0) frameNumber = 0;

    m_cache->setPlayhead(handle, frameNumber);
    notePlaybackRequest(handle, frameNumber);
    auto cached = m_cache->get(handle, frameNumber, tier);
    if (cached) {
        m_perf.cacheHits.fetch_add(1, std::memory_order_relaxed);
        return cached;
    }

    // Keep this path non-blocking. Exact endpoint queueing bypasses the normal
    // stride and rebuild cooldown, so a subsequent request for adjacent N+1
    // is merged independently rather than being suppressed.
    m_perf.totalMisses.fetch_add(1, std::memory_order_relaxed);
    scheduleExactPrefetch(handle, frameNumber, tier);
    return nullptr;
}

std::shared_ptr<CachedFrame> MediaPool::tryGetFrame(
    MediaHandle handle, int64_t frameNumber, ResolutionTier tier)
{
    m_perf.totalRequests.fetch_add(1, std::memory_order_relaxed);

    // Periodic perf report during playback (every ~2s at 30fps = every 60 frames)
    {
        static std::atomic<int> s_tryReportCounter{0};
        if (++s_tryReportCounter % 60 == 0) {
            logPerfReport();
        }
    }

    extendInteractivePlaybackWindow(m_interactivePlaybackUntilMs);

    std::shared_ptr<MediaRevision> revision;
    bool isPackedAlpha = false;
    double sourceFps = 0.0;
    int64_t frameCount = 0;

    // Clamp frame number
    {
        std::lock_guard lock(m_mutex);
        auto* entry = findEntry(handle);
        if (entry) {
            revision = entry->revision;
            if (!revision->current.load()) return {};
            isPackedAlpha = entry->packedAlpha;
            sourceFps = entry->info.fps;
            frameCount = entry->info.frameCount;
            if (entry->info.frameCount > 1 && frameNumber >= entry->info.frameCount)
                frameNumber = entry->info.frameCount - 1;
        }
    }
    if (frameNumber < 0) frameNumber = 0;

    // ── Seek-discontinuity detection ─────────────────────────────────────
    // Clear stale anti-rewind state after backward OR distant forward seeks.
    // Without the forward bound, a cache miss at a new position can return
    // an arbitrarily old frame from this same MP4 handle.
    {
        // Scaled by playback speed: at 24x one displayed frame is 12+
        // source frames, so a fixed distance blanked fast clips.
        const int64_t maxDistance = playbackFallbackDistance(handle);
        std::lock_guard lg(m_lastGoodMtx);
        auto it = m_lastGoodFrame.find(handle);
        if (it != m_lastGoodFrame.end() && it->second) {
            int64_t delta = frameNumber - it->second->frameNumber;
            if (delta < -1 ||
                !isNearbyPlaybackFrame(frameNumber, it->second->frameNumber,
                                       maxDistance)) {
                m_lastGoodFrame.erase(it);
            }
        }
    }

    // Tell the cache where playback is so eviction protects future frames.
    // Previously missing from tryGetFrame — eviction was blind during
    // playback and could evict freshly prefetched ahead-of-playhead frames.
    m_cache->setPlayhead(handle, frameNumber);
    notePlaybackRequest(handle, frameNumber);

    // Helper: update last-good-frame and return.  Ensures tryGetFrame
    // NEVER returns a frame older than the most recent one shown for
    // this handle — preventing the visual "rewind" flicker.
    auto returnFrame = [&](std::shared_ptr<CachedFrame> f) -> std::shared_ptr<CachedFrame> {
        std::lock_guard lg(m_lastGoodMtx);
        if (revision && !revision->current.load()) return {};
        auto& lastGood = m_lastGoodFrame[handle];
        if (lastGood && f->frameNumber < lastGood->frameNumber) {
            // Would go backwards — return the last good frame instead.
            m_perf.nearbyHits.fetch_add(1, std::memory_order_relaxed);
            return lastGood;
        }
        lastGood = f;
        return f;
    };

    // Exact cache hit
    auto cached = m_cache->get(handle, frameNumber, tier);
    if (cached) {
        m_perf.cacheHits.fetch_add(1, std::memory_order_relaxed);
        if (frameCount > 1)
            topUpDecodeAhead(handle, frameNumber, tier, sourceFps, frameCount);
        return returnFrame(std::move(cached));
    }

    // Nearby-frame reuse in non-blocking playback.
    // Use a modest radius (±3) so the compositor can make forward progress
    // during the initial playback burst when only frame 0 is cached.
    // Packed-alpha content keeps a wider radius (±6) because character
    // media is more expensive to decode and warms up slower.
    // Search FORWARD first (frame+d) to prefer making visual progress
    // over going backward, which avoids the "stuck on first frame" freeze.
    const int nearbyRadius = isPackedAlpha ? 6 : 3;
    for (int d = 1; d <= nearbyRadius; ++d) {
        // Forward first — prefer advancing the display over repeating old frames
        cached = m_cache->get(handle, frameNumber + d, tier);
        if (cached) {
            m_perf.nearbyHits.fetch_add(1, std::memory_order_relaxed);
            schedulePrefetch(handle, frameNumber, perfProfile().prefetchAheadFrames, /*urgent=*/true, tier);
            return returnFrame(std::move(cached));
        }
        cached = m_cache->get(handle, frameNumber - d, tier);
        if (cached) {
            m_perf.nearbyHits.fetch_add(1, std::memory_order_relaxed);
            schedulePrefetch(handle, frameNumber, perfProfile().prefetchAheadFrames, /*urgent=*/true, tier);
            return returnFrame(std::move(cached));
        }
    }

    // Try alternate tier as last resort (exact match only — no forward
    // search to avoid the same temporal-jump issue at a different tier).
    // Only upgrade (Half→Full), never downgrade (Full→Half) —
    // compositing a lower-resolution frame at the full viewport produces
    // blurry output.  resolveMediaFrame already rejects wrong-tier frames
    // during export, but this prevents the wrong frame from entering the
    // playback path in the first place.
    ResolutionTier altTier;
    if (tier == ResolutionTier::Half) {
        altTier = ResolutionTier::Full;
    } else {
        altTier = tier;  // no downgrade
    }
    if (altTier != tier) {
        cached = m_cache->get(handle, frameNumber, altTier);
        if (cached) {
            m_perf.nearbyHits.fetch_add(1, std::memory_order_relaxed);
            schedulePrefetch(handle, frameNumber + 1, perfProfile().prefetchAheadFrames, /*urgent=*/false, tier);
            return returnFrame(std::move(cached));
        }
    }

    // Total miss — return last-good frame if available (holds the most
    // recent frame shown for this handle).  This prevents flicker:
    // FrameProducer re-publishes the same composed image, so the display
    // holds steady instead of oscillating between old and new frames.
    {
        std::lock_guard lg(m_lastGoodMtx);
        auto it = m_lastGoodFrame.find(handle);
        if (it != m_lastGoodFrame.end() && it->second) {
            m_perf.nearbyHits.fetch_add(1, std::memory_order_relaxed);
            schedulePrefetch(handle, frameNumber, perfProfile().prefetchAheadFrames, /*urgent=*/true, tier);
            return it->second;
        }
    }

    m_perf.totalMisses.fetch_add(1, std::memory_order_relaxed);
    schedulePrefetch(handle, frameNumber, perfProfile().prefetchAheadFrames, /*urgent=*/true, tier);

    static std::atomic<int> s_tryMissLog{0};
    if (++s_tryMissLog % 30 == 0) {
        spdlog::info("[PERF] tryGetFrame MISS: handle={} frame={} tier={} (prefetch scheduled)",
                     handle, frameNumber, static_cast<int>(tier));
    }
    return nullptr;
}

// ─── isFrameCached (non-blocking probe) ────────────────────────────────────

bool MediaPool::isFrameCached(MediaHandle handle, int64_t frameNumber,
                              ResolutionTier tier) const
{
    return m_cache && m_cache->contains(handle, frameNumber, tier);
}

} // namespace rt
