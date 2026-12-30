/*
 * MediaPool — manages open VideoDecoder instances and the shared FrameCache.
 *
 * Multiple timeline clips can reference the same source file. MediaPool
 * ensures only one decoder is open per file, and routes all frame requests
 * through the shared LRU cache.
 *
 * Thread-safe: clips on the decode thread and the UI thread can both
 * request frames concurrently.
 *
 * Prefetch: A background worker thread decodes ahead of the playhead during
 * sequential playback.  When getFrame(handle, N) detects forward sequential
 * access, it schedules frames N+1..N+K for background decode.  Subsequent
 * getFrame calls for those frames become instant cache hits.
 */

#pragma once

#include "cache/FrameCache.h"
#include "cache/DiskFrameCache.h"
#include "EngineContracts.h"
#include "decode/VideoDecoder.h"
#include "PerformanceProfile.h"
#include "playback/DecodeAheadPlan.h"
#include "playback/RequestTrail.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <thread>

#include "threading/WorkerThread.h"
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rt {

/// Observable source-open state. `Missing` is deliberately narrow: it means
/// MediaPool confirmed that neither the requested path nor a supported
/// fallback exists. Existing-but-undecodable sources stay `Unresolved`.
// Compatibility name retained for media-pool callers. The state itself is
// shared by every external render resource via EngineContracts.h.
using MediaPathState = ResourceLoadState;

// Forward declaration: PrefetchTexturePool drags in Vulkan headers, and
// MediaPool.h is included widely. The unique_ptr<PrefetchTexturePool>
// member below only needs the complete type at the point its destructor
// is instantiated (MediaPool.cpp).
class PrefetchTexturePool;
class GpuPictureMemory;

// convertDecodedToCacheGpu takes a reference to
// per-worker Vulkan state.  Definition lives in MediaPoolPrefetchGpu.h
// (Vulkan-tainted); forward-declared here to keep MediaPool.h clean.
struct WorkerGpuState;

/// Handle returned by MediaPool when media is opened.
using MediaHandle = uint64_t;
constexpr MediaHandle InvalidMedia = 0;

/// Identity retained by workers for one revision of the source.
struct MediaRevision {
    std::atomic<bool> current{true};
    std::atomic<bool> needsProbe{false};

    // Serialize only publication against retirement. Never hold this lock
    // while decoding, waiting on a worker, or acquiring the media pool lock.
    template<class Store>
    bool publish(Store&& store)
    {
        std::lock_guard lock(mutex);
        if (!current.load()) return false;
        store();
        return true;
    }

    bool retire()
    {
        std::lock_guard lock(mutex);
        return current.exchange(false);
    }
private:
    std::mutex mutex;
};

struct MediaEntry
{
    MediaHandle                    handle{0};
    std::filesystem::path          path;
    std::unique_ptr<VideoDecoder>  decoder;
    VideoStreamInfo                info;
    // Immutable across a replacement. Readers may outlive the pool lock,
    // the active revision, or even the entry itself.
    std::shared_ptr<const VideoStreamInfo> publishedInfo;
    std::shared_ptr<MediaRevision> revision = std::make_shared<MediaRevision>();
    int                            refCount{0};

    /// On-disk mtime captured when this entry's stream info was last probed.
    /// open() compares it to the current mtime and re-probes when they differ,
    /// so stream info (hasAudio, dimensions, fps) self-heals when a file is
    /// regenerated in place — e.g. a converted "_H264" file re-rendered with
    /// audio.  Without this, open() dedups purely by path and the stale info
    /// (and thus the drag-ghost / drop audio companion) persists for the whole
    /// session.  Default {} means "unknown" — never triggers a re-probe.
    std::filesystem::file_time_type lastWriteTime{};

    // Sequential-decode tracking (avoids expensive seek for sequential playback)
    int64_t                        lastDecodedFrame{-1};

    // Cached sws context for YUV→BGRA conversion (avoids re-creating per frame).
    // Stored as void* to avoid FFmpeg header dependency here.
    void*                          swsCtx{nullptr};
    int                            swsSrcW{0};
    int                            swsSrcH{0};
    int                            swsSrcFmt{-1};
    int                            swsDstW{0};
    int                            swsDstH{0};

    /// When true, the decoded video has packed-alpha layout (top half = RGB,
    /// bottom half = alpha as greyscale).  decodePrefetchFrame
    /// will unpack inline so cached frames are ready-to-use BGRA at half height.
    bool                           packedAlpha{false};

    /// Diagnostic: tracks which decode path has been logged (0 = none).
    /// Prevents spamming logs — each path logs only once per handle.
    int                            decodePathLogged{0};
};

/// Pool of reusable pixel buffers to avoid per-frame 14.7 MB heap allocations.
/// Prefetch workers decode continuously at 6 workers × ~30 fps = ~180 frames/sec;
/// recycling buffers from evicted cache entries eliminates ~2.6 GB/sec heap churn.
class PixelBufferPool
{
public:
    std::vector<uint8_t> acquire(size_t size)
    {
        std::lock_guard lock(m_mutex);
        if (!m_pool.empty()) {
            auto buf = std::move(m_pool.back());
            m_pool.pop_back();
            // resize() never shrinks capacity, so once a buffer has held a
            // large frame (Wells packed 1080x3776x4 ≈ 16 MB) it pins that
            // capacity forever — 32 pooled buffers ≈ 0.5 GB retained even
            // when the project switches to small media.  Reallocate when
            // the recycled capacity is grossly oversized for the request.
            if (buf.capacity() > 2 * size) {
                buf = std::vector<uint8_t>(size);
            } else {
                buf.resize(size);
            }
            return buf;
        }
        return std::vector<uint8_t>(size);
    }

    void recycle(std::vector<uint8_t>&& buf)
    {
        if (buf.empty()) return;
        std::lock_guard lock(m_mutex);
        if (m_pool.size() < kMaxPooled)
            m_pool.push_back(std::move(buf));
    }

private:
    static constexpr size_t kMaxPooled = 32;
    std::mutex m_mutex;
    std::vector<std::vector<uint8_t>> m_pool;
};

/// What a frame request may wait for, and what it may accept in place of
/// the frame it asked for (MediaPool::requestFrame).
enum class FramePolicy : uint8_t
{
    /// Export: decode inline until the exact frame exists. Never a neighbour,
    /// never a loop pre-decoded cache entry.
    ExactBlocking,
    /// Paused monitor: never blocks. Queues the exact frame and may return a
    /// cached nearby, last-good or blurrier stand-in meanwhile
    /// (result.exact == false).
    ExactOrStandIn,
    /// Temporal endpoints: an exact cache hit or nothing; never blocks.
    ExactCacheOnly,
    /// Scrubbing: cached exact or nearby frame, else a quick Quarter-tier
    /// inline decode on the scrub decoder.
    Scrub,
    /// Playback: never blocks; nearby and last-good frames allowed.
    BestEffort,
};

struct FrameRequest
{
    MediaHandle    handle{0};
    int64_t        frame{0};
    ResolutionTier tier{ResolutionTier::Full};
    FramePolicy    policy{FramePolicy::BestEffort};
    /// ExactBlocking: convert the decoded picture on the GPU (see
    /// RenderSnapshot::gpuSourceConvert).
    bool           gpuConvert{false};
};

struct FrameResult
{
    std::shared_ptr<CachedFrame> frame;
    /// frame is the requested source frame (after the clamp to the media's
    /// range). Its tier can still differ: playback accepts a sharper tier.
    bool    exact{false};
    /// The source frame the request was answered for, after the clamp.
    int64_t resolvedFrame{0};
};

/// Task for the background prefetch thread.
struct PrefetchTask
{
    std::shared_ptr<MediaRevision> revision;
    MediaHandle            handle{0};
    std::filesystem::path  filePath;
    int64_t                frameNumber{0};
    ResolutionTier         tier{ResolutionTier::Full};
    double                 fps{30.0};
    VideoStreamInfo        info{};
    bool                   packedAlpha{false};
    bool                   urgent{false};
    /// Exact temporal endpoint request. These tasks bypass decode-ahead
    /// stride/cooldown coalescing and are protected from a normal queue
    /// rebuild until a worker claims them.
    bool                   exactRequest{false};
    /// True for export (forceExact) decodes: force native source dimensions
    /// regardless of the requested preview tier.
    bool                   exportFullRes{false};
    /// Export to an encoder that takes more than 8 bits: deliver
    /// CachedFrame::rgba16f, or nothing (getDeepColorFrame).
    bool                   deepColor{false};
};

/// Whether an export's software decoder should run on frame threads. They are
/// several times faster for pictures in a row, but each seek means opening the
/// decoder again. So a file that is read backwards (a reversed clip seeks for
/// every frame) is better off on slice threads, until it is read in order
/// again.
struct FrameThreadPolicy
{
    static constexpr int kRun           = 12;   ///< pictures in a row worth reopening for
    static constexpr int kShortRunLimit = 8;    ///< short runs in a row, then slice threads

    int run{0};         ///< pictures in a row since the last seek
    int shortRuns{0};   ///< seeks in a row that came before kRun pictures

    void noteSeek() noexcept
    {
        shortRuns = run >= kRun ? 0 : shortRuns + 1;
        run = 0;
    }
    void noteNext() noexcept { ++run; }
    [[nodiscard]] bool wanted() const noexcept
    {
        return run >= kRun || shortRuns < kShortRunLimit;
    }
};

/// Per-handle state for the prefetch worker (separate decoder, sws ctx).
struct PrefetchDecoderState
{
    std::shared_ptr<MediaRevision> revision;
    std::unique_ptr<VideoDecoder>  decoder;
    int64_t                        lastDecodedFrame{-1};
    /// Wall-clock time of last use — used for LRU eviction so freshly
    /// opened decoders (with low frame numbers) aren't prematurely evicted.
    std::chrono::steady_clock::time_point lastUsed{};
    void*                          swsCtx{nullptr};
    int                            swsSrcW{0};
    int                            swsSrcH{0};
    int                            swsSrcFmt{-1};
    int                            swsDstW{0};
    int                            swsDstH{0};
    /// Number of consecutive slow hardware decodes.  A single slow frame
    /// from GPU contention (e.g., another decoder opening at a shot
    /// boundary) is NOT enough to permanently switch to software — that
    /// causes catastrophic SW decode of large packed-alpha frames.  We
    /// only fall back after multiple consecutive slow frames.
    int                            consecutiveSlowHwFrames{0};
    /// swscale thread count for this decoder's CPU convert (ThreadedSws.h):
    /// 1 for prefetch workers, 0 (one per core) for the lone scrub/export
    /// decoders.
    int                            swsThreads{1};
    /// Export decoder: a full-quality sequential stream. It never falls back
    /// to the slow-hardware software path, and a software decode runs on
    /// frame threads.
    bool                           exportDecoder{false};
    /// Software decode is frame-threaded. Such a decoder is reopened instead
    /// of flushed when it has to seek (see decodePrefetchFrame).
    bool                           frameThreaded{false};
    FrameThreadPolicy              frameThreadPolicy;
    /// This file's picture timestamps don't map onto frame numbers (a start
    /// offset, a gap): a precise seek landed off its target. decodePrefetchFrame
    /// stops checking labels against timestamps for it.
    bool                           timestampsUnreliable{false};
    /// The next decode must seek: the last sequential picture's timestamp
    /// disagreed with its label (see decodePrefetchFrame).
    bool                           forceReseek{false};
};

/// One serialized on-demand decoder for a media handle. Exact export and
/// interactive scrub requests can arrive from different render consumers;
/// both the VideoDecoder and its cached SwsContext are strictly single-user.
/// Shared ownership keeps the state alive while invalidation removes it from
/// the handle map, and `retired` prevents a late holder from reopening it.
struct ScrubDecoderSlot
{
    std::mutex           mutex;
    PrefetchDecoderState state;
    bool                 retired{false};
    /// Export slots only: the newest exact frames, oldest first. A source
    /// frame repeats when a 24p clip sits in a 30p sequence or a clip is
    /// slowed down, and Optical Flow / Frame Blending step back and forth
    /// between two neighbours; answering those from here saves a keyframe
    /// seek, which can mean decoding the file from its start.
    static constexpr size_t kRecentExactFrames = 3;
    std::deque<std::shared_ptr<CachedFrame>> recentExactFrames;
    /// Export slots only: GPU state for converting decoded pictures on the
    /// GPU (the prefetch workers' path) instead of swscale on the CPU.
    std::shared_ptr<WorkerGpuState> exportGpu;
};

class MediaPool
{
public:
    /// Create a pool with an optional shared frame cache.
    /// If no cache is provided, one is created with default capacity.
    explicit MediaPool(std::shared_ptr<FrameCache> cache = nullptr);
    ~MediaPool();

    // Non-copyable
    MediaPool(const MediaPool&) = delete;
    MediaPool& operator=(const MediaPool&) = delete;

    // ── Open / Close ────────────────────────────────────────────────────

    /// Open a media file and return a handle. If the file is already open,
    /// increments the reference count and returns the existing handle.
    /// Returns InvalidMedia on failure.
    [[nodiscard]] MediaHandle open(const std::filesystem::path& filePath);

    /// Open a media file given a UTF-8-encoded path string. Callers across the
    /// app hold paths as UTF-8 std::strings (QString::toStdString(), pathToUtf8(),
    /// serialized clip paths). The plain std::filesystem::path(std::string)
    /// constructor decodes via the ANSI codepage on Windows and mangles any
    /// non-CP_ACP character (e.g. U+FF5C '｜' in yt-dlp filenames), so this
    /// overload routes through utf8ToPath() to preserve the bytes losslessly.
    [[nodiscard]] MediaHandle open(const std::string& utf8Path);

    /// Asynchronously open a media file on a background worker thread.
    /// Returns immediately. The handle (when ready) can be retrieved later
    /// via isPathOpen()/findHandleByPath() or the standard open() call,
    /// which becomes a fast no-op once the async open has completed.
    /// Used by the compositor at shot boundaries to avoid stalling the
    /// playback thread on the ~500ms NVDEC initialization cost.
    void openAsync(const std::filesystem::path& filePath);

    /// Non-blocking query: is this path currently open in the pool?
    [[nodiscard]] bool isPathOpen(const std::filesystem::path& filePath) const;

    /// Return the current non-blocking state for a media path.
    [[nodiscard]] MediaPathState pathState(
        const std::filesystem::path& filePath) const;

    /// Release a handle. Decrements refcount. When refcount reaches 0,
    /// the decoder is closed and all cached frames for that media are evicted.
    void release(MediaHandle handle);

    /// Close all media. Clears the frame cache.
    void closeAll();

    /// Release the file handle for a single path — closes the decoder
    /// and the shared-mode HANDLE without reopening.  Safe to call on
    /// paths that aren't open (no-op).  Used before live-reload to
    /// guarantee Explorer can recreate the file after deleting it.
    void closePath(const std::filesystem::path& filePath);

    /// Force a single media file to be re-read from disk after its
    /// contents changed (live file replacement / edited Color Matte).
    /// Evicts the CPU + disk frame cache for the file, cancels pending
    /// prefetch.  When reopenDecoder is true (default), re-probes the new
    /// file's stream info IN PLACE (the entry decoder only probes and is
    /// closed again).  When false, the stream info is left as it was.
    /// Either way no HANDLE stays open, so Explorer can recreate the file;
    /// the decoders that decode reopen on the next getFrame().
    /// The handle and the path→handle mapping are intentionally preserved:
    /// every consumer that cached the handle (compositor, Source Monitor,
    /// clips) keeps it and transparently receives freshly decoded pixels
    /// on the next getFrame() — no path re-resolution required.
    /// Returns the (preserved) handle so the caller can also evict GPU-side
    /// textures for it: GpuTextureCache is keyed by mediaId+frame+tier, and
    /// because the handle is preserved that key is unchanged — it would
    /// otherwise keep serving the stale uploaded texture. Returns
    /// InvalidMedia if the path was not open.
    [[nodiscard]] MediaHandle invalidatePath(const std::filesystem::path& filePath,
                                              bool reopenDecoder = true);

    /// Snapshot of every source file currently open in the pool (the
    /// canonical resolved paths actually decoded — covers timeline clips,
    /// bin/source-monitor previews, prewarm/lookahead opens, regardless of
    /// clip subtype). Used by the live file-swap watcher so it watches what
    /// the app actually touches rather than re-deriving it from clip types.
    [[nodiscard]] std::vector<std::filesystem::path> openMediaPaths() const;

    /// Clear the set of paths permanently cached as failed-to-open.
    /// Call this when opening a new project so transient open failures
    /// (e.g. slow external drives, virus scanner locks) from a previous
    /// session don't prevent the same files from being opened now.
    void clearFailedPaths();

    /// Set a callback invoked (on the calling thread, outside the pool
    /// mutex) right after a NEW media file is opened. The live file-swap
    /// watcher uses this to arm a watch on the just-opened path. Pass {}
    /// to clear. The callback must be cheap and thread-safe (open() is
    /// called from prefetch workers, the compositor, and the UI thread).
    void setOnMediaOpened(std::function<void(std::filesystem::path)> cb);

    // ── Frame access ────────────────────────────────────────────────────

    /// The one way a renderer asks for a source frame: the policy says what
    /// it may wait for and accept instead; the result says whether it got the
    /// frame it asked for. The calls below are its building blocks; the
    /// compositor and MediaSourceService use only requestFrame. Thumbnails,
    /// AnimationVideoCache and the live-replace re-decode still call getFrame
    /// directly for a plain blocking decode.
    [[nodiscard]] FrameResult requestFrame(const FrameRequest& request);

    /// Get a decoded frame from cache, or decode on demand.
    /// Returns nullptr on failure.
    ///
    /// forceExact: used by export.  Skips the ±N nearby-frame "frame drop"
    /// fallback and forces a blocking, frame-accurate inline decode of the
    /// EXACT frame.  Without it, a cache miss during export returns the
    /// previous frame as a stale neighbor → frame duplication / stutter.
    [[nodiscard]] std::shared_ptr<CachedFrame> getFrame(
        MediaHandle handle, int64_t frameNumber,
        ResolutionTier tier = ResolutionTier::Full,
        bool scrubMode = false,
        bool forceExact = false,
        bool gpuConvert = false);

    /// getFrame(forceExact) for an encoder that takes more than 8 bits: the
    /// picture at its own size as half floats (CachedFrame::rgba16f), without
    /// `pixels`. Null when it can't be decoded, or no shader converts it
    /// (Nv12Converter::handles).
    [[nodiscard]] std::shared_ptr<CachedFrame> getDeepColorFrame(
        MediaHandle handle, int64_t frameNumber);

    /// Non-blocking frame access for playback.
    /// Returns a cached frame (exact or nearby) WITHOUT ever decoding inline.
    /// On miss, schedules urgent prefetch and returns nullptr so the
    /// compositor can skip or reuse the previous frame — matching Premiere
    /// Pro's "never stall the render thread" playback design.
    [[nodiscard]] std::shared_ptr<CachedFrame> tryGetFrame(
        MediaHandle handle, int64_t frameNumber,
        ResolutionTier tier = ResolutionTier::Full);

    /// Non-blocking exact-frame access for consumers that need two stable
    /// temporal endpoints. Unlike tryGetFrame(), this never substitutes a
    /// nearby or last-good frame and does not advance the anti-rewind state.
    /// A miss schedules urgent decode-ahead and returns nullptr.
    [[nodiscard]] std::shared_ptr<CachedFrame> tryGetExactFrame(
        MediaHandle handle, int64_t frameNumber,
        ResolutionTier tier = ResolutionTier::Full);

    /// Exact cache lookup with no side effects beyond marking the playhead:
    /// a miss schedules nothing. Export uses it before its own blocking
    /// decode — tryGetExactFrame's miss queued a background decode of the
    /// same frame, so every export frame was decoded twice.
    [[nodiscard]] std::shared_ptr<CachedFrame> peekExactFrame(
        MediaHandle handle, int64_t frameNumber,
        ResolutionTier tier = ResolutionTier::Full);

    /// Release the export decoders (forceExact getFrame). Call when an
    /// export run ends; they also give way to each other on an LRU cap.
    void releaseExportDecoders();

    /// Schedule background decode-ahead for sequential playback.
    /// Called automatically by getFrame on sequential access.
    /// When urgent=true, the first frame is pushed to the front of the
    /// prefetch queue so workers pick it up immediately.
    void schedulePrefetch(MediaHandle handle, int64_t afterFrame,
                          int count = perfProfile().prefetchAheadFrames,
                          bool urgent = false,
                          ResolutionTier tier = ResolutionTier::Full);

    /// Seed an upcoming cut without moving the playhead of an active take from the same file.
    void prefetchCutFrame(MediaHandle handle, int64_t frameNumber, ResolutionTier tier)
    {
        scheduleExactPrefetch(handle, frameNumber, tier, /*upcoming=*/true);
    }

    /// Set project frame rate so prefetch can skip unnecessary source frames.
    void setProjectFps(double fps);

    /// Set the current playback speed (1.0 = normal, 4.0 = 4×, etc.).  At high
    /// speed the player only displays every ~Nth source frame, so the prefetch
    /// strides by N and decodes ONLY the frames that will actually be shown —
    /// otherwise it wastes (N-1)/N of the decoder on frames that are skipped,
    /// which is why heavy videos can't keep up at 4× while procedural Spine
    /// (no decode) plays fine.
    void setPlaybackSpeed(double s);

    /// Per-clip rate hint for decode-ahead.  The compositor calls this for
    /// every video clip it maps (render and lookahead prewarm): `frame` is
    /// the frame it is requesting, `exactPos` the fractional source position
    /// that frame came from, `sourceFramesPerSecond` how fast the clip
    /// consumes source (clip speed x source fps), `bothNeighbours` whether a
    /// temporal mode needs floor+ceil.  Decode-ahead then fetches exactly
    /// the frames a sped-up clip will show instead of every frame.  Hints
    /// expire after kRateHintTtl, so a file later played elsewhere (Source
    /// Monitor) falls back to plain decode-ahead.  One hint per FILE: two
    /// clips of the same file at different speeds on screen at once share
    /// it (last writer wins — the other clip falls back to nearby frames).
    /// `info` (the file's stream info) supplies its fps and keyframe index.
    void noteClipFrameRate(MediaHandle handle, int64_t frame, double exactPos,
                           double sourceFramesPerSecond, bool bothNeighbours,
                           const VideoStreamInfo* info);

    /// Live playback of a very fast clip (>= kKeyframeOnlyPlaybackSpeed,
    /// clip speed x shuttle) shows keyframes only: the keyframe to show for
    /// `frame`, or nullopt when this file isn't in that mode (no fresh rate
    /// hint, slower, intra-only or unindexed file).  Callers use it ONLY for
    /// live playback renders, never paused/scrub/export.
    [[nodiscard]] std::optional<int64_t> playbackKeyframeFor(
        MediaHandle handle, int64_t frame) const;

    /// How far (source frames) a stand-in may be from the requested frame
    /// during playback: kMaxPlaybackFallbackDistanceFrames displayed frames'
    /// worth, so a 24x clip isn't blanked by one late decode (and in
    /// keyframe-only mode at least one keyframe gap).
    [[nodiscard]] int64_t playbackFallbackDistance(MediaHandle handle) const;

    // ── Queries ─────────────────────────────────────────────────────────

    /// Get stream info for an opened media.
    [[nodiscard]] std::shared_ptr<const VideoStreamInfo> getInfo(MediaHandle handle) const;

    /// Get the file path for a handle.
    [[nodiscard]] std::filesystem::path getPath(MediaHandle handle) const;

    /// Check if a handle is valid.
    [[nodiscard]] bool isValid(MediaHandle handle) const;

    /// Number of currently open media files.
    [[nodiscard]] size_t openCount() const;

    /// Diagnostic snapshot of the prefetch queue + per-handle bookkeeping.
    /// Used by the perf reporter to detect runaway queue growth during
    /// scrubbing or playback degradation.
    struct PrefetchStats {
        size_t queueDepth{0};      ///< Pending PrefetchTasks in m_prefetchQueue
        size_t ownedHandles{0};    ///< Distinct handles claimed by prefetch workers
        size_t scrubDecoders{0};   ///< Live scrub-decoder instances (UI thread cache)
    };
    [[nodiscard]] PrefetchStats prefetchStats() const;

    // ── Playback Performance Metrics ──────────────────────────────────
    // Atomic counters tracking frame delivery during playback.
    // Logged every 2 seconds so we can measure the impact of each
    // pipeline change with hard numbers.
    struct PerfMetrics {
        std::atomic<uint64_t> cacheHits{0};         // exact frame in FrameCache
        std::atomic<uint64_t> nearbyHits{0};        // ±N frame returned (frame drop)
        std::atomic<uint64_t> staleReturns{0};      // last-good-frame returned
        std::atomic<uint64_t> inlineDecodes{0};     // blocking decode on caller thread
        std::atomic<uint64_t> prefetchDeliveries{0};// frames decoded by prefetch workers
        std::atomic<uint64_t> totalMisses{0};       // nullptr returned (compositor skips layer)
        std::atomic<uint64_t> totalRequests{0};     // total getFrame + tryGetFrame calls
        std::atomic<uint64_t> prefetchScheduled{0}; // prefetch tasks enqueued
        std::atomic<uint64_t> prefetchTooLate{0};   // decode-ahead frames skipped: playback was past them
        std::atomic<uint64_t> avgDecodeUs{0};       // rolling average decode time in microseconds
        // UPGRADE_PLAN Phase 9: per-window counts of decode dispatch.
        // gpuResidentDecoded covers convertDecodedToCacheGpu successes;
        // cpuConvertDecoded covers convertDecodedToCache. The ratio tells
        // an operator whether the GPU-resident path is actually firing
        // (high ratio = working), or being skipped (low ratio = eligibility
        // failure, e.g. packed-alpha, headless, or flag off).
        std::atomic<uint64_t> gpuResidentDecoded{0};
        std::atomic<uint64_t> cpuConvertDecoded{0};
        // UPGRADE_PLAN A: zero-copy CUDA→Vulkan NVDEC path.  Counted
        // SEPARATELY from gpuResidentDecoded (mutually exclusive) — both
        // produce GPU-resident CachedFrames, but only ZC skips the
        // transferHardwareFrame CPU bounce.  Sum (gpuResidentDecoded +
        // zeroCopyDecoded) = all GPU-resident decodes in the window.
        std::atomic<uint64_t> zeroCopyDecoded{0};
        // A sequential decode whose picture timestamp disagreed with the
        // requested frame; it was re-decoded through a precise seek.
        std::atomic<uint64_t> labelReseeks{0};
        // A precise seek that landed off its target: that file's timestamps
        // are not checked any more (timestampsUnreliable).
        std::atomic<uint64_t> labelMismatches{0};

        void reset();
    };
    PerfMetrics m_perf;

    /// Log a performance report and reset counters. Called periodically.
    void logPerfReport();

    // ── Loop pre-decode (public API) ────────────────────────────────────
    /// Maximum frames for loop pre-decode eligibility.
    /// Covers ~20 seconds at 30fps so short character animations can be
    /// pre-decoded once at project-load and serve 100% cache hits thereafter.
    static constexpr int64_t LOOP_PREDECODE_MAX_FRAMES = 600;

    /// Start background pre-decode of all frames for a short looping video.
    /// Safe to call multiple times — duplicate calls are no-ops.
    /// `priority` is the clip's earliest playback start tick (lower = sooner =
    /// scheduled first).  When the worker pool is at capacity, lower-priority
    /// tasks queue while higher-priority ones run, so clips needed sooner
    /// finish their pre-decode first.
    /// Decoding starts at this file's last requested frame; `startFrameHint`
    /// (wrapped to the loop) is used when nothing has been requested yet.
    void startLoopPreDecode(MediaHandle handle, ResolutionTier tier = ResolutionTier::Full,
                            int64_t priority = 0, int64_t startFrameHint = 0);

    // ── Disk cache ──────────────────────────────────────────────────────
    /// Attach a persistent disk-backed second-level cache.
    /// Call after construction, before opening any media.
    void setDiskCache(std::shared_ptr<DiskFrameCache> dc);

    /// Get the disk cache (may be null).
    [[nodiscard]] DiskFrameCache* diskCache() const noexcept;

    /// Quick non-blocking probe: is this exact (handle, frame, tier) in the
    /// in-memory FrameCache right now? Used by play-start preroll to wait
    /// for upcoming frames to land before declaring playback ready.
    [[nodiscard]] bool isFrameCached(MediaHandle handle, int64_t frameNumber,
                                     ResolutionTier tier = ResolutionTier::Full) const;

    std::atomic<bool> m_destroying{false};

private:
    MediaEntry* findEntry(MediaHandle handle);
    const MediaEntry* findEntry(MediaHandle handle) const;

    // ── Prefetch background worker ──────────────────────────────────────
    // PREFETCH_THREAD_COUNT total workers; workers [0 .. PREFETCH_NVDEC_
    // WORKERS-1] are eligible for NVDEC hardware decode and the rest do
    // software decode.  Per-worker eligibility/affinity rules live in
    // MediaPoolPrefetchSchedule.cpp::acceptable() — that is the source
    // of truth; this header just sizes the pools.
    //
    // P5 (CLAUDE_IMPROVEMENT_PLAN): PREFETCH_NVDEC_WORKERS was 4 prior
    // to 2026-05-14.  Combined with 4 concurrent loop pre-decode workers
    // and the on-demand playhead decoder, peak NVDEC pressure reached
    // ~9 sessions — well past consumer NVDEC's 2-3 concurrent-decode
    // budget.  The user's own comment in CompositeServiceFrame.cpp
    // documented "count=8 urgent prefetch flooded NVDEC + the graphics
    // queue with ~16-24 simultaneous urgent decodes and tripped TDR."
    // Reduced to 2 to cap peak NVDEC sessions at ~4 (2 prefetch + 1
    // loop + 1 playhead).
    //
    // PREFETCH_AHEAD_COUNT lowered 60 → 12 (2026-05-22 perf fix).
    // The previous count=60 meant every cache miss in tryGetFrame/getFrame
    // scheduled 60 frames worth of decode work.  Under aggressive scrub
    // (~50 missed positions/sec across multiple clips), the scheduler
    // queue would balloon to 3000+ tasks and the NVDEC + compute-queue
    // pipeline saturated at ~235 fps of decode — 8× the 30 fps playback
    // rate the user actually needs.  That saturation is what produced
    // the 120-180 ms compositor `submit=` stalls observed at 2026-05-22
    // 12:53 after a scrub burst: the compositor's submit on the shared
    // compute queue queued behind a wall of prefetch convert+copy work.
    //
    // 12 = ~400 ms of lookahead at 30 fps Full tier, which is enough to
    // mask the round-trip latency between request and decode without
    // generating 8× the necessary work.  After scrub stops the user
    // typically settles within ~200 ms and 12 ahead frames cover the
    // next ~400 ms of playback while the regular lookahead refills.
    //
    // The proper architectural fix is UPGRADE_PLAN §1.3 Path C
    // (separate graphics + async-compute queues for compositor vs
    // prefetch); this is a tighten-the-knob mitigation in the
    // meantime.  Once Path C lands, these knobs can return higher.
    //
    // These three values now live in rt::PerformanceProfile
    // (perfProfile().prefetchAheadFrames / prefetchThreadCount /
    // nvdecWorkers) so they can be scaled per-machine and by the Boost
    // toggle — see the retired BOOST_MODE_PLAN doc (git history).  The defaults above remain
    // the behaviour-neutral baseline.  nvdecWorkers is always clamped by
    // the GPU's real NVENC/NVDEC session cap before it is raised.

    void startPrefetchThread();
    void stopPrefetchThread();
    void prefetchWorker(int workerId);
    /// Merge one exact temporal endpoint into the bounded prefetch queue.
    /// Unlike schedulePrefetch(), this does not stride or honor the rebuild
    /// cooldown, so adjacent N/N+1 requests cannot suppress one another.
    void scheduleExactPrefetch(MediaHandle handle, int64_t frameNumber,
                               ResolutionTier tier, bool upcoming = false);
    /// Per-worker GPU state is passed in as a pointer so it can be null
    /// for the scrub-path caller (MediaPoolFrame.cpp) that has no worker.
    /// Defined nullable for forward-compatibility; the dispatch helper
    /// short-circuits to the CPU path on null + feature-flag-off.
    std::shared_ptr<CachedFrame> fetchForPolicy(
        MediaHandle handle, int64_t frameNumber, ResolutionTier tier,
        FramePolicy policy, bool singleFrameMedia, bool gpuConvert);

    /// What a decode on the calling thread is for.
    enum class InlineDecode : uint8_t
    {
        Scrub,
        Export,            ///< converted on the CPU
        ExportGpu,         ///< ... on the GPU
        ExportDeepColor,   ///< ... to CachedFrame::rgba16f
    };
    /// Decode a frame now, on the file's scrub or export decoder. Its result
    /// goes into no cache.
    std::shared_ptr<CachedFrame> decodeInline(
        MediaHandle handle, const std::shared_ptr<MediaRevision>& revision,
        int64_t frameNumber, ResolutionTier tier, InlineDecode purpose);

    std::shared_ptr<CachedFrame> decodePrefetchFrame(
        PrefetchDecoderState& state, const PrefetchTask& task,
        WorkerGpuState* wgs = nullptr);
    std::shared_ptr<CachedFrame> convertDecodedToCache(
        PrefetchDecoderState& state, const PrefetchTask& task,
        DecodedFrame& decoded, int64_t frameNumber);
    /// For PrefetchTask::deepColor. Waits for the GPU. In
    /// MediaPoolPrefetchConvertGpu.cpp.
    std::shared_ptr<CachedFrame> convertDecodedToRgba16f(
        PrefetchDecoderState& state, const PrefetchTask& task,
        DecodedFrame& decoded, WorkerGpuState* wgs);

public:
    /// UPGRADE_PLAN Phase 4: GPU-resident sibling of convertDecodedToCache.
    /// Routes the YUV → BGRA conversion (every layout Nv12Converter handles)
    /// through Nv12Converter and writes the result into
    /// a per-frame pooled VkImage, so the compositor can sample without a
    /// CPU↔GPU round-trip.  Falls back to nullptr on any eligibility failure
    /// (packed-alpha, headless build, unsupported format, device-lost, etc.);
    /// callers must respond by calling the CPU convertDecodedToCache.
    /// Definition in MediaPoolPrefetchConvertGpu.cpp.
    ///
    /// Public so the free dispatch helper tryConvertDecodedToCacheGpu
    /// (MediaPoolPrefetchGpu.h) can call it without `friend` noise.
    std::shared_ptr<CachedFrame> convertDecodedToCacheGpu(
        PrefetchDecoderState& state, const PrefetchTask& task,
        DecodedFrame& decoded, int64_t frameNumber,
        WorkerGpuState& wgs);

    /// App calls this after GpuContext::init() succeeds.
    /// Allocates m_prefetchTexPool, which the ctor could not create
    /// because GpuContext was not initialised at that point.  Idempotent;
    /// safe to call multiple times.  Without this call, the GPU-resident
    /// prefetch path stays disabled and every frame takes the CPU path.
    void onGpuContextReady();

    /// Shared producer-side timeline VkSemaphore used by every prefetch
    /// convert+copy submission to signal a monotonically increasing
    /// value. Each CachedFrame
    /// produced by convertDecodedToCacheGpu carries the value its
    /// submission signalled; the compositor waits on the per-frame
    /// max value before sampling — replacing the previous synchronous
    /// CPU fence wait that was the main throughput bottleneck under
    /// seek-recovery and fast playback rates.
    ///
    /// Returned as uint64_t (VkSemaphore handle) so callers outside
    /// the GPU layer don't need volk.h.  Returns 0 until
    /// onGpuContextReady() succeeds.
    [[nodiscard]] uint64_t prefetchTimelineSem() const noexcept;

    /// Atomic ++ and return the next value to signal.  Called once per
    /// convert+copy submission; the same value is also stored in the
    /// produced CachedFrame's producerTimelineValue field.
    /// Caller MUST hold prefetchTimelineSubmitMutex() from this call through
    /// the queue submit that signals the value: timeline signals must be
    /// strictly increasing in submission order, and concurrent workers could
    /// otherwise submit value N after N+1.
    [[nodiscard]] uint64_t nextPrefetchTimelineValue() noexcept;
    [[nodiscard]] std::mutex& prefetchTimelineSubmitMutex() noexcept
    {
        return m_prefetchTimelineSubmitMutex;
    }

private:

    // ── Loop pre-decode ─────────────────────────────────────────────────
    // For short looping videos (idle character animations), decode ALL
    // frames into the FrameCache on a background thread so that random-
    // access playback is 100% cache hits.
    // (Public startLoopPreDecode declared above.)
    void loopPreDecodeWorker(MediaHandle handle, std::filesystem::path path,
                             VideoStreamInfo info, ResolutionTier tier,
                             int64_t startFrameHint,
                             std::shared_ptr<MediaRevision> revision);

    mutable std::mutex                             m_mutex;
    std::unordered_map<MediaHandle, MediaEntry>     m_entries;
    std::unordered_map<std::string, MediaHandle>    m_pathToHandle; // canonical path → handle
    std::function<void(std::filesystem::path)>      m_onMediaOpened; // live-swap watcher hook
    std::unordered_set<std::string>                 m_failedPaths;  // paths that failed to open (no retry)

    // UPGRADE_PLAN Phase 3: recycled VkImage pool for the GPU-resident
    // prefetch decode path. Null when GpuContext is not initialised
    // (headless / no-Vulkan builds) — prefetch workers must tolerate
    // null and fall back to the CPU path. Phase 4 is the first consumer.
    //
    // DECLARATION-ORDER NOTE (2026-05-24): m_prefetchTexPool MUST be
    // declared BEFORE m_cache and m_diskCache so reverse-order
    // destruction destroys it LAST.  Both caches transitively own
    // shared_ptr<Texture>s whose deleter (makePooledTexture's lambda)
    // recycles into this pool — destroying the pool first would AV in
    // the DiskFrameCache writer thread on shutdown as it drained its
    // queue, hitting the pool's already-freed unordered_map.  See the
    // lifetime invariant in PrefetchTexturePool.h.
    std::unique_ptr<PrefetchTexturePool>            m_prefetchTexPool;

    std::shared_ptr<FrameCache>                     m_cache;
    std::shared_ptr<DiskFrameCache>                 m_diskCache;
    std::shared_ptr<PixelBufferPool>                m_pixelPool;
    /// Where software decoders put their pictures, for the GPU to read there.
    std::shared_ptr<GpuPictureMemory>               m_pictureMemory;
    uint64_t                                        m_nextHandle{1};

    // Shared timeline semaphore for cross-queue
    // memory visibility between prefetch (compute queue) and
    // compositor (graphics queue).  Created in onGpuContextReady,
    // destroyed in the destructor.  Stored as uint64_t (VkSemaphore
    // handle) to keep volk.h out of MediaPool.h.  m_prefetchTimelineValue
    // is fetch_add'd once per convert+copy submission; the produced
    // CachedFrame stores the value it received.
    uint64_t                                        m_prefetchTimelineSem{0};
    std::atomic<uint64_t>                            m_prefetchTimelineValue{0};
    std::mutex                                       m_prefetchTimelineSubmitMutex;

    // Prefetch thread pool state
    std::vector<WorkerThread>                        m_prefetchThreads;
    mutable std::mutex                               m_prefetchMutex;
    std::condition_variable                           m_prefetchCv;
    std::atomic<bool>                                m_prefetchRunning{false};
    std::deque<PrefetchTask>                         m_prefetchQueue;
    std::atomic<double>                                m_projectFps{30.0}; // for frame-stride optimization
    /// Any prefetch worker may decode plain (non-packed) video on NVDEC.
    /// False until onGpuContextReady, and on session-capped GPUs, where only
    /// workers [0, nvdecWorkers) may — the rest decode in software.
    std::atomic<bool>                                  m_anyWorkerMayUseNvdec{false};
    std::atomic<double>                                m_playbackSpeed{1.0}; // for high-speed decode striding

    struct ClipRateHint
    {
        int64_t frame{0};
        double  exactPos{0.0};
        double  sourceFramesPerSecond{0.0};
        bool    bothNeighbours{false};
        double  sourceFps{0.0};                          ///< the file's fps
        std::shared_ptr<const KeyframeIndex> keyframes;  ///< may be null
        std::chrono::steady_clock::time_point at{};
    };
    /// Fresh hint for `handle` (copy), or nullopt.  Takes m_rateHintMutex.
    [[nodiscard]] std::optional<ClipRateHint> freshRateHint(MediaHandle handle) const;
    /// Keyframe-only playback applies to this hint (speed x shuttle).
    [[nodiscard]] bool keyframeOnly(const ClipRateHint& hint) const;
    static constexpr auto kRateHintTtl = std::chrono::milliseconds(500);
    mutable std::mutex                                 m_rateHintMutex;
    std::unordered_map<MediaHandle, ClipRateHint>      m_rateHints;  ///< by m_rateHintMutex

    void notePlaybackRequest(MediaHandle handle, int64_t frame);
    /// Is playback past `frame` of the task's file already? With `decodeTime`:
    /// will it be, once the frame is decoded?
    [[nodiscard]] bool playbackIsPast(
        const PrefetchTask& task, int64_t frame,
        std::optional<RequestTrail::Clock::duration> decodeTime = std::nullopt) const;
    std::unordered_map<MediaHandle, RequestTrail>      m_requestTrails;  ///< by m_rateHintMutex

    /// The last decode-ahead plan of a file. Protected by m_prefetchMutex.
    struct LastPlan {
        /// When: a cooldown avoids rebuilding the queue every frame tick.
        std::chrono::steady_clock::time_point at;
        /// The last frame it covers (all of them, until it is made).
        int64_t through{INT64_MAX};
    };
    std::unordered_map<MediaHandle, LastPlan> m_lastPlan;
    // Last frame requested per handle: the reference for pruning, ordering
    // and loop start. Frame numbers of different files are unrelated, so a
    // pool-wide playhead dropped and misordered other files' decode-ahead.
    // Protected by m_prefetchMutex.
    std::unordered_map<MediaHandle, int64_t> m_handlePlayheadFrame;
    // Per-handle prefetch ownership (handle -> worker id).
    // Ensures only ONE worker services a given handle at a time, which forces
    // sequential frame decoding on the fast path (~10ms/frame) and avoids
    // multiple workers each paying the cold-seek cost (40-110ms/frame).
    // Covers ALL handles (not just packed-alpha).  An owning worker releases
    // ownership when no more tasks for its handle remain in the queue.
    std::unordered_map<MediaHandle, int>           m_prefetchPackedOwner;

    // ── Async-open background worker ────────────────────────────────────
    // A single dedicated worker that serially opens media files queued by
    // openAsync().  Keeps the playback thread off the ~500ms NVDEC init
    // cost when shots transition to characters that aren't loaded yet.
    void openWorkerLoop(std::stop_token stop);
    void startOpenWorker();
    void stopOpenWorker();
    WorkerThread                                     m_openWorker;
    mutable std::mutex                               m_openWorkerMutex;
    std::condition_variable_any                      m_openWorkerCv;   // waits on the stop_token
    std::deque<std::filesystem::path>                m_openWorkerQueue;
    std::unordered_set<std::string>                  m_openWorkerInFlight; // canonical paths currently queued/opening
    std::atomic<bool>                                m_openWorkerRunning{false};

    // Loop pre-decode state (short looping videos decoded entirely into cache)
    // A small worker pool drains a priority queue ordered by playback start
    // tick — clips needed sooner finish their pre-decode first.  Replaces
    // the older "spawn a thread per call + race a counting_semaphore" model
    // which gave back-of-queue clips arbitrary FIFO latency.
    /// NVDEC on RTX 4090 supports 5+ concurrent sessions; 4 loop workers
    /// + 4 prefetch NVDEC workers = 8 potential sessions.  FFmpeg
    /// auto-falls back to software if the HW limit is hit — no crash risk.
    // P5 (CLAUDE_IMPROVEMENT_PLAN): reduced from 4 to 1 on 2026-05-14.
    // Loop pre-decode is background warm-up for looping clips (character
    // idles); serializing it does not affect real-time playback (the
    // first iteration through the loop still cold-decodes on demand
    // and warm-starts the cache for subsequent iterations).  Reducing
    // to 1 eliminates 3 concurrent NVDEC sessions that were contending
    // with the playhead decoder + prefetch workers, contributing to
    // shot-boundary TDR events (see perf_log.txt:3032 — 62.9 ms
    // composite during atlas re-upload + simultaneous prefetch).
    static constexpr int LOOP_PREDECODE_MAX_CONCURRENT = 1;
    struct LoopPreDecodeTask {
        std::shared_ptr<MediaRevision> revision;
        int64_t                 priority;   // earliest playback start tick (lower = sooner)
        uint64_t                seq;        // FIFO tiebreaker
        MediaHandle             handle;
        std::filesystem::path   path;
        VideoStreamInfo         info;
        ResolutionTier          tier;
        int64_t                 startFrameHint{0};
        // Greater = lower scheduling priority.  std::priority_queue is a
        // max-heap, so we invert: smaller priority value pops first.
        bool operator<(const LoopPreDecodeTask& o) const {
            if (priority != o.priority) return priority > o.priority;
            return seq > o.seq;
        }
    };
    std::mutex                                       m_loopPreDecodeMutex;
    std::condition_variable_any                      m_loopPreDecodeCv;   // waits on the stop_token
    std::set<MediaHandle>                            m_loopPreDecodeActive;
    std::set<MediaHandle>                            m_loopPreDecodeDone;
    std::priority_queue<LoopPreDecodeTask>           m_loopPreDecodeQueue;
    std::vector<WorkerThread>                        m_loopPreDecodeThreads;
    uint64_t                                         m_loopPreDecodeSeq{0};
    void startLoopPreDecodeWorkers();
    void stopLoopPreDecodeWorkers();
    void loopPreDecodeDispatcher(std::stop_token stop);

    // Last-good-frame map: stores the most recent successfully decoded frame
    // per handle during playback.  On cache miss, getFrame returns this
    // instead of blocking on inline decode — matching Premiere Pro's
    // "never stall the render thread" design.  Prefetch workers fill the
    // real frames in the background while the stale frame is displayed.
    mutable std::mutex                               m_lastGoodMtx;
    std::unordered_map<MediaHandle, std::shared_ptr<CachedFrame>> m_lastGoodFrame;

    // ── Dedicated scrub decoder ─────────────────────────────────────────
    // FrameProducer, Source Monitor, and export may all request these from
    // different threads. Serialize per handle so unrelated media still decode
    // in parallel while one decoder/SwsContext is never entered concurrently.
    mutable std::mutex m_scrubDecodersMutex;
    std::unordered_map<MediaHandle, std::shared_ptr<ScrubDecoderSlot>>
        m_scrubDecoders;
    /// The handle's slot (created on first use). The decoder itself is
    /// opened by the caller under slot->mutex.
    std::shared_ptr<ScrubDecoderSlot> getScrubDecoder(MediaHandle handle);
    void acceptFreshProbe(MediaHandle handle, const std::shared_ptr<MediaRevision>& revision,
                          const VideoStreamInfo& info);
    void retireScrubDecoder(MediaHandle handle);
    void retireAllScrubDecoders();

    // ── Export decoders ─────────────────────────────────────────────────
    // forceExact (export) requests decode on their own slots, so export and
    // interactive scrub never seek one shared decoder back and forth, and a
    // software export decode can use frame threads. Capped by LRU: a frame
    // rarely has more than a few video layers, and each frame-threaded
    // decoder holds several frames.
    static constexpr size_t kMaxExportDecoders = 6;
    mutable std::mutex m_exportDecodersMutex;
    std::unordered_map<MediaHandle, std::shared_ptr<ScrubDecoderSlot>>
        m_exportDecoders;
    std::vector<MediaHandle> m_exportDecoderRecency;   ///< oldest first
    std::shared_ptr<ScrubDecoderSlot> getExportDecoder(MediaHandle handle);

    /// How playback walks this file: source frames per displayed frame
    /// (source/sequence fps x clip speed x shuttle speed) plus the phase
    /// anchor from the compositor's latest rate hint.  See DecodeAheadPlan.h.
    [[nodiscard]] DecodeAheadRate decodeAheadRate(MediaHandle handle,
                                                  double sourceFps) const;
    /// On an exact playback hit, queue decode-ahead once the window ahead of
    /// `frameNumber` is less than half full (see tryGetFrame).
    void topUpDecodeAhead(MediaHandle handle, int64_t frameNumber,
                          ResolutionTier tier, double sourceFps,
                          int64_t frameCount);
    void retireExportDecoder(MediaHandle handle);

    // Real-time preview requests extend this deadline so opportunistic
    // background work can back off during cold playback startup.
    std::atomic<int64_t>                             m_interactivePlaybackUntilMs{0};

    // Prefetch decoders are thread-local inside each worker — no shared state.
};

} // namespace rt
