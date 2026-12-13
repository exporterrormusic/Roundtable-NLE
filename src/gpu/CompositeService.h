/*
 * CompositeService — Timeline video compositing pipeline orchestration.
 *
 * Extracted from TimelineWorkspace to separate the rendering/compositing
 * subsystem from UI orchestration.  Lives in gpu/ — no Qt dependency.
 *
 * Owns: composite frame orchestration, layer building, prewarm, spine
 *       rendering, the frames held between frames (CompositeHold), and
 *       the CompositeEngine (GPU compositing pipeline).
 *
 * GPU resources (command buffers, staging ring, texture cache, upload
 * manager, layer pool) are owned by CompositeEngine, accessible via
 * engine().
 *
 * ── The "Composite*" layer map (top → bottom) ──────────────────────────────
 *
 *   CompositeService          THIS FILE.  The API the rest of the app calls
 *     │                       (compositeFrame for preview AND export).
 *     │                       Layer building (CompositeServiceLayerBuild),
 *     │                       prewarm, spine, sticky-frame policy.
 *     ▼
 *   CompositeEngine           GPU resource owner + per-frame orchestration:
 *     │                       upload → effects → transitions → composite →
 *     │                       readback, in one submit.  Owns StagingRing,
 *     │                       GpuUploadManager, GpuTextureCache, layer pool.
 *     ▼
 *   GpuRenderGraph            (render_graph/) DAG pass scheduler — builds
 *     │                       the frame's pass list from the execution plan,
 *     │                       computes barriers, dispatches into the command
 *     │                       buffer.  See CompositeEngineRenderGraph.cpp.
 *     ▼
 *   Compositor (: ICompositor)  Lowest level — the Vulkan draw itself
 *                             (pipelines, descriptor sets, blend modes).
 *                             ICompositor exists so tests can mock it.
 *
 * Specialised renderers (SpineRenderer, TransitionRenderer, TextRenderer,
 * EffectProcessor, Nv12Converter) are siblings invoked by CompositeEngine /
 * CompositeService, not layers of this stack.
 *
 * ── One frame, start to finish ─────────────────────────────────────────────
 *
 *   renderFrame / compositeFrame          CompositeServiceFrame.cpp
 *     → compositeFrameImpl: guards (shutdown, modal dialog, recursion
 *       depth, composite lock), then its stages in order
 *                                         CompositeServiceFrameStages.cpp
 *       (list and shared request: CompositeServiceFrameState.h)
 *         segment cache, composite LRU, shot-boundary warm-up
 *         buildLayersForFrame             CompositeServiceLayerBuild*.cpp
 *         settle hold / stale frame / static reuse
 *                                         core/playback/CompositeHold.h
 *     → tryCompositeOnGpu                 CompositeServiceGpuOrchestration.cpp
 *     → CompositeEngine::composite → compositeViaRenderGraph
 *       (stage list and shared frame state: CompositeEngineFrame.h)
 *         begin, graph, compositor layers, masks
 *                                         CompositeEngineRenderGraph.cpp
 *         upload / effect / transition / composite / readback passes
 *                                         CompositeEnginePasses.cpp
 *         submit, result frame, slow-frame log
 *                                         CompositeEngineSubmit.cpp
 *
 * New behaviour goes into the stage that owns it; keep both stage lists
 * (the FrameState and FrameRecording headers) in step with the code.
 * Pixel changes are caught by tests/ui/test_golden_frames.cpp.
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "threading/WorkerThread.h"
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Forward-declared Vulkan types used in the GPU spine zero-copy path.
struct VkDescriptorImageInfo_T;
#include <vulkan/vulkan_core.h>

struct VkDescriptorImageInfo;

#include "CompositeServiceLayerBuild.h"
#include "SpineRendererCacheKey.h"
#include "cache/FrameCache.h"
#include "playback/CompositeHold.h"
#include "playback/EngineContracts.h"
#include "playback/GpuResidentDecode.h"
#include "playback/MediaSourceService.h"  // ResolutionTier
#include "decode/VideoDecoder.h"          // 4.2 passthrough decoder (header is libav-free)
#ifdef ROUNDTABLE_HAS_SPINE
#include "spine/SpineEngine.h"
#endif

// CompositeEngine is in global scope (not rt::) to work around a C2888
// compiler issue with volk's Vulkan type redefinitions.
class CompositeEngine;
struct CompositeCacheKey;

namespace rt {

// Forward declarations
class AnimationVideoCache;
class AudioEngine;
class CachePolicy;
class Clip;
class Compositor;
class EffectProcessor;
class GraphicClip;
class ImageClip;
class MediaPool;
class PngPuppetClip;
class ModelManager;
class Nv12Converter;
class SpineRenderer;
class SpineClip;
class VideoClip;
class Project;
class RenderGpuResources;
class SegmentRenderCache;
class SequenceClip;
class SnapshotPublisher;
class ShotPresetManager;
class Texture;
class Timeline;
class RenderConfigProbe;
class TitleClip;
class TransitionRenderer;
struct CachedFrame;

class CompositeService {
public:
    enum class GpuResourceMode {
        Shared,
        Isolated,
    };

    explicit CompositeService(GpuResourceMode gpuResourceMode = GpuResourceMode::Shared);
    ~CompositeService();

    /// Suppress all GPU compositing while a modal dialog is active.
    /// Set by the UI layer before showing modal dialogs (QDialog::exec).
    /// During modal dialogs, paint events still fire for widgets behind
    /// the dialog, and invoking the Vulkan compositor from a paint event
    /// cascade can overflow the NVIDIA driver stack (stack overflow in
    /// nvoglv64.dll).  The compositor returns the last good cached frame
    /// when suppressed, avoiding crashes while keeping the display valid.
    static void setModalDialogActive(bool active) noexcept {
        s_modalDialogActive.store(active, std::memory_order_release);
    }
    [[nodiscard]] static bool isModalDialogActive() noexcept {
        return s_modalDialogActive.load(std::memory_order_acquire);
    }

    /// Thread-local re-entrancy counter for compositeFrame().
    /// Unlike the mutex try_lock, this detects recursive calls on the
    /// SAME thread (e.g. signal re-entrancy during GPU compositing).
    /// When non-zero on entry, compositeFrame returns the last good frame
    /// immediately, preventing deep recursive compositing that would
    /// exhaust the call stack and cause a STACK_OVERFLOW crash.
    static int& compositeDepth() noexcept {
        static thread_local int s_depth = 0;
        return s_depth;
    }

    // ── UPGRADE_PLAN: GPU-resident decode + CUDA↔Vulkan zero-copy ───────
    //
    // Master switch for the prefetch GPU-resident decode pipeline and
    // its zero-copy CUDA→Vulkan branch.  Default ON as of 2026-05-21
    // (the legacy CPU upload path is reachable as a kill-switch only,
    // via the ROUNDTABLE_GPU_RESIDENT_DECODE=0 env var).
    //
    // When ON:
    //   - Prefetch workers produce GPU-resident CachedFrames; the
    //     compositor's GpuUploadManager::uploadLayer GPU-resident
    //     branch lifts the descriptor straight from the CachedFrame
    //     instead of paying a CPU→GPU upload.
    //   - On NVDEC-decoded H.264, frames take the zero-copy path
    //     (CudaVulkanInterop shared buffer + convertFromVkBuffer),
    //     skipping the transferHardwareFrame CPU bounce entirely.
    //
    // When OFF (env-var kill switch only):
    //   - Prefetch produces CPU-pixel CachedFrames as it did before
    //     2026-05-21; compositor uploads as before.  Used to diagnose
    //     regressions or to compare cold-start latency against the
    //     new path.
    // The flag itself lives in core (playback/GpuResidentDecode.h).
    static void setGpuResidentDecode(bool on) noexcept {
        GpuResidentDecode::setEnabled(on);
    }
    [[nodiscard]] static bool gpuResidentDecodeEnabled() noexcept {
        return GpuResidentDecode::enabled();
    }

private:
    struct RenderExecutionOutcome {
        RenderResultStatus status{RenderResultStatus::Pending};
        std::string warning;
        /// Some visual clip had no frame yet; the answer is a stand-in.
        bool provisional{false};

        void report(RenderResultStatus newStatus, std::string message)
        {
            if (status == RenderResultStatus::Failed)
                return;
            if (newStatus == RenderResultStatus::Failed ||
                status == RenderResultStatus::Pending) {
                status = newStatus;
                warning = std::move(message);
            }
        }
    };

    static std::atomic<bool> s_modalDialogActive;

public:
    // Non-copyable
    CompositeService(const CompositeService&) = delete;
    CompositeService& operator=(const CompositeService&) = delete;

    // ── Dependency injection ────────────────────────────────────────────
    void setTimeline(Timeline* t) { m_timeline = t; }
    void setMediaPool(MediaPool* p) { m_mediaPool = p; }
    void setMediaSourceService(MediaSourceService* s) { m_mediaSources = s; }
    void setModelManager(ModelManager* m) { m_modelManager = m; }
    void setProject(Project* p) { m_project = p; }
    void setShotPresetManager(ShotPresetManager* m) { m_shotPresetManager = m; }
    /// Live preview service: render-thread work reads the publisher's latest
    /// snapshot instead of the live m_timeline/m_project, which only the UI
    /// thread may touch. Snapshot-bound (export) services leave this unset.
    void setSnapshotPublisher(const SnapshotPublisher* p) noexcept { m_snapshotPublisher = p; }
    /// Snapshot-bound (export) service: the immutable snapshot whose
    /// timeline/project this service is bound to. Lets segment-cache hashing
    /// resolve nested sequences when the snapshot carries no Project.
    void bindRenderSnapshot(std::shared_ptr<const RenderSnapshot> s) noexcept
    {
        m_boundSnapshot = std::move(s);
    }

    // ── Core compositing ────────────────────────────────────────────────
    /// Composite a frame for the given tick.
    ///
    /// @param isNestedRecursion  Internal flag: when true, the call is a
    ///        recursive descent into a nested sequence (SequenceClip ->
    ///        inner timeline). The inner composite skips the cache-side-
    ///        effects (clearLru, last-good write, settle-window
    ///        bookkeeping) so the recursive frame does not pollute the
    ///        outer composite's cached state. Without this, the presenter
    ///        can read the inner frame as the last good composite -- visible
    ///        as the nested sequence "glitching to its original frame
    ///        every other display tick" during playback / scrub.
    std::shared_ptr<CachedFrame> compositeFrame(int64_t tick, uint32_t outW, uint32_t outH,
                                                 bool scrubMode,
                                                 bool isNestedRecursion = false,
                                                 bool stillMode = false,
                                                 std::optional<ResolutionTier> tierOverride = std::nullopt);

    /// Request-based compositing entry point. New preview/export callers use
    /// this overload so render intent, quality, output policy, and immutable
    /// snapshot ownership travel together across thread boundaries.
    ///
    /// The positional overload above remains as a compatibility adapter for
    /// older callers and captures the service defaults once at entry.
    std::shared_ptr<CachedFrame> compositeFrame(
        const RenderRequest& request,
        bool isNestedRecursion = false);

    /// Result-aware request entry point.  This is the canonical API for new
    /// scheduler/export code; compositeFrame(RenderRequest) is its legacy
    /// frame-only adapter.
    [[nodiscard]] RenderResult renderFrame(
        const RenderRequest& request,
        bool isNestedRecursion = false);

    /// Phase 4.2 — export 16-bit-float passthrough.  If the composite at
    /// `tick` is a single full-frame opaque >8-bit BT.709-limited-SDR video
    /// clip rendered 1:1 to (outW,outH), decode that one source frame, GPU-
    /// convert it to RGBA16F, and return a CachedFrame carrying BOTH the
    /// RGBA16F (depth==16, rgba16f — for the 10-bit encoder via encodeFrame16f)
    /// AND a dithered 8-bit BGRA `pixels` copy (so the export-preview display
    /// works unchanged).  Returns nullptr when NOT eligible or on ANY failure,
    /// so the caller falls back to the normal 8-bit compositeFrame — a bug here
    /// only degrades export to 8-bit, it never corrupts output.
    ///
    /// MUST be serialized on the calling CompositeService's compositor thread.
    /// Isolated export services use their private converter and command pool;
    /// legacy live services retain the shared GpuContext path.
    std::shared_ptr<CachedFrame> tryBuild16fPassthrough(int64_t tick,
                                                        uint32_t outW, uint32_t outH,
                                                        bool preserveAlpha = true);

    /// Enqueue a prewarm request on the background thread.
    /// Returns immediately — the work runs asynchronously on m_prewarmThread.
    void prewarmPlaybackResources(int64_t tick, uint32_t outW, uint32_t outH);

    /// Scan the timeline window (tick, tick + lookaheadTicks] and pre-open
    /// media files + schedule first-frame prefetch for upcoming clips that
    /// are NOT yet active.  Throttled internally to run at most every ~100ms.
    /// This eliminates the 150-200ms "cold decoder open" stall at every shot
    /// boundary during playback — the decoder is already warm by the time
    /// the playhead reaches the clip.
    void prewarmUpcomingShots(
        int64_t tick,
        std::optional<bool> forceFullResolutionOverride = std::nullopt,
        Timeline* timelineOverride = nullptr);

    // ── Shutdown ─────────────────────────────────────────────────────────
    /// Gracefully shut down GPU work.  Waits for all in-flight submissions,
    /// destroys GPU resources, and prevents new work from starting.
    void shutdown();

    /// Set the shutdown flag WITHOUT destroying GPU resources yet.
    /// Call this EARLY in App::~App (Phase 1) so any compositeFrame
    /// invoked during the subsequent Qt widget-tree teardown (via
    /// signals fired by destroyed widgets) returns nullptr immediately
    /// instead of running the full composite path on a partially-
    /// torn-down timeline / project.  The full shutdown() still runs
    /// later at the normal point.
    ///
    /// Without this, the Qt deleteChildren cascade in
    /// MainWindow::~MainWindow can re-enter compositeFrame, which then
    /// AVs on stale container state (the May 2026 deterministic crash
    /// at roundtable.exe+0x3DE88B observed across multiple sessions).
    void requestShutdown() noexcept {
        m_shutdown.store(true, std::memory_order_release);
    }

    // ── Cache management ────────────────────────────────────────────────
    /// Invalidate composite result LRU (thread-safe, lock-free flag).
    /// Immediately forgets the held frames (CompositeHold) so stale frames
    /// are not returned during invalidation.  Sets an atomic flag that
    /// compositeFrame() checks on its next acquisition of
    /// m_compositeMutex (the FrameProducer thread is the sole
    /// compositor, so the flag is always picked up promptly).
    void requestCacheInvalidation() {
        // Advance immediately so a render racing the deferred clear cannot
        // retrieve an entry produced before this edit.
        m_liveCacheGeneration.fetch_add(1, std::memory_order_acq_rel);
        m_cacheInvalidateRequested.store(true, std::memory_order_release);
        m_hold.clearAll();
    }

    /// A3: range-scoped invalidation.  Drops only LRU entries whose
    /// tick is in [fromTick, toTick].  Cheap enough to call
    /// directly without the atomic-flag dance (acquires
    /// m_compositeMutex with try_lock; if busy, falls back to full
    /// invalidation via requestCacheInvalidation()).  Edits that
    /// modify a known time range should prefer this.
    void requestCacheInvalidationRange(int64_t fromTick, int64_t toTick);

    /// Try to invalidate immediately (used when caller holds no lock).
    void invalidateCacheDirect();

    /// Monotonic identity used by the live composite LRU. Exposed for
    /// diagnostics/tests; callers advance it through the invalidation API.
    [[nodiscard]] uint64_t liveCacheGeneration() const noexcept {
        return m_liveCacheGeneration.load(std::memory_order_acquire);
    }

    // ── GPU display mode ────────────────────────────────────────────────
    void setGpuDisplayMode(bool on) { m_gpuDisplayMode = on; }
    [[nodiscard]] bool gpuDisplayMode() const noexcept { return m_gpuDisplayMode; }

    // ── Playback resolution tier ────────────────────────────────────────
    // Controls the ResolutionTier compositeFrame() requests from MediaPool
    // for video layers.  Driven by the program-monitor playback-resolution
    // dropdown (Full/1/2/1/4/1/8).  Lower tiers decode fewer pixels, cache
    // smaller frames, and upload less data each frame — the single biggest
    // lever for playback smoothness at the cost of preview resolution.
    void setPlaybackTier(ResolutionTier t) {
        m_playbackTier.store(static_cast<uint8_t>(t), std::memory_order_relaxed);
    }
    [[nodiscard]] ResolutionTier playbackTier() const noexcept {
        return static_cast<ResolutionTier>(
            m_playbackTier.load(std::memory_order_relaxed));
    }

    // ── Segment render cache (§4.6 slice 2c — preview pre-render) ────────
    // Cache of COMPOSITED output frames so a pre-rendered ("green") stretch
    // replays from cache instead of re-compositing.  Owned here because the
    // compositor is its sole producer/consumer.  May be null before init.
    [[nodiscard]] SegmentRenderCache* segmentRenderCache() noexcept {
        return m_segmentRenderCache.get();
    }

    /// FOREGROUND "Render In to Out" driver: composite every frame-aligned
    /// tick in [fromTick, toTick] and store the output in the segment cache.
    /// Mirrors export — the CALLER MUST STOP PLAYBACK first (this is not the
    /// playback compositor's thread).  Frames render at the current
    /// playbackTier(); already-fresh frames (matching configHash) are skipped.
    /// Returns the number of frames newly rendered.  `shouldCancel`, if set,
    /// is polled before each frame to allow a non-modal UI to abort; do NOT
    /// drive this from a modal dialog (the s_modalDialogActive guard would
    /// suppress compositing).  `onProgress(done,total)` reports progress.
    int renderRangeToCache(int64_t fromTick, int64_t toTick,
                           uint32_t outW, uint32_t outH,
                           const std::function<bool()>& shouldCancel = {},
                           const std::function<void(int, int)>& onProgress = {},
                           bool forceFullResolution = false);

    /// Measured wall-time (ms) the compositor last spent producing a FRESH
    /// frame at `tick` during real-time playback, or -1 if never measured.
    /// Feeds the render bar's measured-cost classification (a clip the static
    /// heuristic thinks is cheap but that actually blows the frame budget shows
    /// red, and vice-versa).  Free: the time is already measured for the
    /// COMPOSITE-SLOW diagnostic; this just remembers it.
    [[nodiscard]] float measuredFrameCostMs(int64_t tick) const;

    /// True if a composited frame for `tick` is fresh in the segment cache at
    /// the current playbackTier and config — used by the render bar to paint a
    /// pre-rendered ("green") span.  Cheap: hashes the config at `tick` and
    /// probes the cache without disturbing LRU order.
    [[nodiscard]] bool isTickCached(int64_t tick, RenderConfigProbe* probe = nullptr) const;

    /// Export write-through: store a finished EXPORT frame (full-res, CPU
    /// pixels already present) into the segment cache at the Full tier, keyed
    /// by configHash.  Called by RenderQueue right where it hands the frame to
    /// the encoder, so a FIRST export populates the cache and a re-export (or
    /// post-edit re-export, per configHash) reuses it.  The caller guarantees
    /// this is a full-resolution frame, so this does NOT gate on
    /// forceFullResolution (it runs on the export worker thread, after that
    /// flag has been reset).  Skips frames already fresh.  Thread-safe.
    void cacheExportFrame(int64_t tick,
                          const std::shared_ptr<CachedFrame>& frame);

    /// Enable/disable the 2c-READ consult: when on, compositeFrame() early-
    /// returns a matching cached segment frame instead of re-compositing —
    /// the actual playback speedup.  DEFAULT ON (runtime-verified): a cold
    /// cache is free via the count()==0 fast-out, so this only does work once
    /// a range has been pre-rendered.  Kept as a kill switch.
    void setSegmentCacheReadEnabled(bool on) noexcept {
        m_segmentCacheReadEnabled.store(on, std::memory_order_relaxed);
    }
    [[nodiscard]] bool segmentCacheReadEnabled() const noexcept {
        return m_segmentCacheReadEnabled.load(std::memory_order_relaxed);
    }

    // Force Full resolution — used by ExportPanel for preview and export
    // frames.  Overrides character video tier from Half to Full.
    void setForceFullResolution(bool force) noexcept {
        m_forceFullResolution.store(force, std::memory_order_relaxed);
    }
    [[nodiscard]] bool forceFullResolution() const noexcept {
        return m_forceFullResolution.load(std::memory_order_relaxed);
    }

    /// Alpha export (Phase 4.2): when true, the GPU composite keeps a straight-
    /// alpha (transparent) background instead of flattening over black, so a
    /// ProRes-4444 / PNG export carries a real alpha channel.  Set by the Export
    /// Panel preview/render for the duration of an alpha export; defaults false
    /// so viewport/playback are unaffected.
    void setExportAlpha(bool keep) noexcept {
        m_exportAlpha.store(keep, std::memory_order_relaxed);
    }
    [[nodiscard]] bool exportAlpha() const noexcept {
        return m_exportAlpha.load(std::memory_order_relaxed);
    }

    // ── Media handle management ─────────────────────────────────────────
    /// Look up a cached media handle by path. Returns 0 if not found.
    /// Thread-safe via m_openMediaHandlesMutex (accessed by prewarm thread,
    /// FrameProducer thread, and UI thread).
    [[nodiscard]] uint64_t findMediaHandle(const std::string& path) const {
        std::lock_guard lock(m_openMediaHandlesMutex);
        auto it = m_openMediaHandles.find(path);
        return it != m_openMediaHandles.end() ? it->second : 0;
    }
    /// Register (or update) a media handle for the given path.
    void registerMediaHandle(const std::string& path, uint64_t handle) {
        std::lock_guard lock(m_openMediaHandlesMutex);
        m_openMediaHandles[path] = handle;
    }
    void clearMediaHandles() {
        std::lock_guard lock(m_openMediaHandlesMutex);
        m_openMediaHandles.clear();
    }
    /// Drop the cached handle for a single path so the next composite
    /// re-resolves it via MediaPool::open() (picking up a file whose
    /// contents changed on disk, e.g. an edited Color Matte).
    void forgetMediaPath(const std::string& path) {
        std::lock_guard lock(m_openMediaHandlesMutex);
        m_openMediaHandles.erase(path);
    }

    /// Evict every cached GPU texture belonging to a media handle. Called
    /// after MediaPool::invalidatePath() on a live file replacement: the
    /// GpuTextureCache is keyed by (mediaId, frame, tier) and the handle
    /// is preserved across invalidation, so without this the compositor
    /// keeps drawing the stale uploaded texture even though MediaPool now
    /// decodes the new file. Defined in the .cpp (needs CompositeEngine).
    void invalidateMediaTextures(uint64_t mediaId);

    // ── Title rendering ─────────────────────────────────────────────────
    // (GraphicClips render through rt::renderGraphicClip with the sequence's
    // own resolution — see CompositeServiceLayerBuild.)
    std::shared_ptr<CachedFrame> renderTitleClip(TitleClip* clip, int64_t tick,
                                                  uint32_t outW, uint32_t outH);

    // ── Cache policy ────────────────────────────────────────────────────
    /// Install the CachePolicy (may be null).  CompositeService stores the
    /// pointer for per-frame generation ticks + playhead-window updates,
    /// and forwards it to CompositeEngine for budgets/VRAM pressure.
    void setCachePolicy(rt::CachePolicy* policy);

    // ── Composite engine access ─────────────────────────────────────────
    [[nodiscard]] CompositeEngine* engine() const noexcept { return m_engine.get(); }
    [[nodiscard]] bool usesIsolatedGpuResources() const noexcept
        { return m_renderGpuResources != nullptr; }

    /// VRAM usage percentage (0-100) from GPU texture cache, or 0 if none.
    [[nodiscard]] int vramUsagePercent() const;

    // ── Composite mutex ──────────────────────────────────────────────────
    // Protects compositeFrame() execution. Recursive because a nested
    // SequenceClip evaluates a child graph context synchronously while the
    // outer frame still owns the compositor and its GPU resources.
    std::recursive_mutex& compositeMutex() { return m_compositeMutex; }

    // ── Last good composite ─────────────────────────────────────────────
    // Kept for bounded recursion and exception safety. The normal
    // compositeFrame() path does not return stale frames.
    std::shared_ptr<CachedFrame> lastGoodComposite() const {
        return m_hold.lastGood();
    }

#ifdef ROUNDTABLE_HAS_SPINE
    // ── Spine shared data ───────────────────────────────────────────────
    struct SpineSharedData {
        ResourceLoadState loadState{ResourceLoadState::Unresolved};
        std::string loadWarning;
        std::vector<std::vector<uint8_t>> pagePixels;
        std::vector<int> pageWidths;
        std::vector<int> pageHeights;
        std::vector<bool> pagePMA;
        bool pagePixelsUnpremultiplied{false};
        bool boundsCached{false};
        float stableBoundsX{0}, stableBoundsY{0};
        float stableBoundsW{0}, stableBoundsH{0};
        /// The box a clip playing `animation` is framed by — the same one
        /// COMPOSE uses (SpineParsedSkeleton::framingBox).  Every loader
        /// sets `parsed`, so preview and export agree; the setup-pose
        /// stableBounds stand in only while it is missing.
        [[nodiscard]] SpineBox framingBox(const std::string& animation) const;
        bool gpuTexturesUploaded{false};
        std::string skelPath;
        std::string atlasPath;
        std::vector<uint8_t> skelBytes;
        std::string atlasText;
        std::string atlasDir;
        // Parsed atlas + SkeletonData, shared by every clip of this
        // character.  Set by the loaders (before publish) or by the first
        // getOrCreateSpineState(); later clips skip the ~50 ms re-parse.
        std::shared_ptr<SpineParsedSkeleton> parsed;
    };

    struct SpineCPUState {
        SpineEngine engine;
        std::shared_ptr<SpineSharedData> shared;
        std::shared_ptr<CachedFrame> cachedFrame;
        int64_t cachedTick{-1};
        // Clip-driven settings the engine was last configured with.
        // Used to detect a stale engine after the clip is mutated
        // out-of-band (undo/redo, shot switch, scripting) and re-apply
        // them cheaply without a skeleton/atlas reload.
        std::string appliedCharKey;  // spineCharKey() at load time
        std::string appliedAnim;
        bool        appliedLooping{false};
        bool        appliedTalking{false};
        float       appliedSpeed{1.0f};
        bool        appliedValid{false};
    };

    static std::string spineCharKey(const SpineClip& clip);
    std::shared_ptr<SpineSharedData> getOrCreateSharedSpineData(
        const SpineClip& clip, const std::string& assetsDir);
    /// Returned states are borrowed. Hold compositeMutex() for their entire
    /// use, including animation evaluation and mesh extraction.
    SpineCPUState* getOrCreateSpineState(SpineClip* clip);
    SpineCPUState* tryGetSpineState(SpineClip* clip);
    [[nodiscard]] ResourceLoadState spineResourceState(
        const SpineClip& clip) const;
    [[nodiscard]] std::string spineResourceWarning(
        const SpineClip& clip) const;
    std::shared_ptr<CachedFrame> renderSpineClip(SpineClip* clip, int64_t tick,
                                                  uint32_t outW, uint32_t outH);
    void preloadSpineAssets();
    void warmNewSpineClips();

    /// Get shared spine data for overlay sizing (null if not loaded).
    [[nodiscard]] std::shared_ptr<const SpineSharedData> getSpineSharedDataForOverlay(
        const std::string& charName, const std::string& outfit, int stance) const;

    // Callback for schedule-based spine loading (set by UI layer)
    using SpineLoadCallback = std::function<void(const std::string& charName,
                                                  const std::string& outfit,
                                                  int stance,
                                                  const std::string& assetsDir)>;
    void setSpineLoadScheduler(SpineLoadCallback cb) { m_spineLoadScheduler = std::move(cb); }

    // Serialized with rendering (called from UI after background load).
    void integrateSpineSharedData(const std::string& key,
                                  std::shared_ptr<SpineSharedData> shared);
    void removeSpinePendingKey(const std::string& key);
    bool isSpinePending(const std::string& key) const;
    bool addSpinePendingKey(const std::string& key);

    // ── Shared GPU atlas pages (one upload per character) ──────────────
    /// Upload `shared.pagePixels` to GPU textures on the CALLING thread
    /// (the background spine loader) so the first composite of a character
    /// only binds them instead of a 50-125 ms synchronous upload on the
    /// frame producer.  No-op once shutdown has begun.  Thread-safe.
    void preuploadSpineAtlas(const std::string& key,
                             const SpineSharedData& shared);
    /// Complete page set for `key` (empty if not uploaded yet).
    [[nodiscard]] std::vector<std::shared_ptr<Texture>>
        spineGpuPages(const std::string& key) const;
    /// Record pages a renderer uploaded itself so other renderer sizes
    /// (scrub 960x540 vs playback 1920x1080) reuse them.
    void storeSpineGpuPages(const std::string& key,
                            std::vector<std::shared_ptr<Texture>> pages);

    // ── Spine futures ──────────────────────────────────────────────────
    /// Remove completed futures to avoid unbounded growth, then push a new one.
    void drainCompletedSpineFutures();
    void addSpineFuture(std::future<void> f);

    // ── Spine shared-data cache (read-only + keyed insert/lookup) ────
    /// Borrowed cache views/pointers require compositeMutex() for their entire use.
    [[nodiscard]] const std::unordered_map<std::string, std::shared_ptr<SpineSharedData>>&
        spineSharedCache() const { return m_spineSharedCache; }
    [[nodiscard]] std::shared_ptr<SpineSharedData> findSpineSharedData(const std::string& key) const;
    void storeSpineSharedData(const std::string& key, std::shared_ptr<SpineSharedData> data);

    // ── Animation name cache (keyed find/store) ─────────────────────
    [[nodiscard]] const std::vector<std::string>* findAnimNames(const std::string& key) const;
    void storeAnimNames(const std::string& key, std::vector<std::string> names);

    // ── Per-clip spine CPU state cache ──────────────────────────────
    void evictSpineState(uint64_t clipId);
    void purgeDeadSpineStates(const std::unordered_set<uint64_t>& liveIds);
    /// Re-apply the clip's animation/looping/talking/speed to its cached
    /// spine engine if they have drifted (e.g. after undo/redo). Cheap
    /// no-op when nothing changed; replaces the engine if identity changed.
    void resyncSpineClip(SpineClip* clip);
    [[nodiscard]] const std::unordered_map<uint64_t, std::unique_ptr<SpineCPUState>>&
        spineCache() const { return m_spineCache; }

    /// Get the animation video cache (may be null).
    [[nodiscard]] AnimationVideoCache* animVideoCache() const { return m_animVideoCache.get(); }
    /// Create the animation video cache if it doesn't exist.
    void initAnimVideoCache(MediaPool* pool);
#endif

    // ── Reset (new timeline / project close) ────────────────────────────
    // Device loss is fatal. GpuContext fires a failure callback which the UI
    // translates into the recovery-save and Restart/Quit flow.
    void reset();

private:
    /// Request-local settings consumed while evaluating one composite.  The
    /// public setters remain legacy defaults, but an in-flight request never
    /// rereads them after this value has been captured.
    struct RenderExecutionPolicy {
        bool preferGpuOutput{false};
        bool forceFullResolution{false};
        bool preserveAlpha{false};
        bool measureRealtimeCost{false};
        bool nv12Output{false};   // export readback as NV12 (RenderOutputFormat)
        bool gpuSourceConvert{false};   // export decodes convert on the GPU
        // Live playback and active scrubbing: optical flow analyses a smaller
        // picture. The paused frame that follows uses the full network.
        bool draftOpticalFlow{false};
    };

    /// Model graph and policy captured once for a render. Child sequence
    /// evaluation copies this value and replaces only `timeline`.
    struct RenderExecutionContext {
        Timeline* timeline{nullptr};
        Project* project{nullptr};
        RenderExecutionPolicy policy{};
        uint64_t editVersion{0};
        bool immutableSnapshot{false};
        RenderExecutionOutcome* outcome{nullptr};
        FrameDiagnostics* diagnostics{nullptr};
        /// Snapshot whose `sequences` back this render (held for the whole
        /// render): the live preview's latest publish, or an export snapshot
        /// that carries sequences instead of a Project. Nested sequences
        /// resolve through it, not `project`.
        std::shared_ptr<const RenderSnapshot> sequenceSnapshot{};
    };

    /// Context for a live-service render: the latest published snapshot when
    /// a publisher is attached, else the bound m_timeline/m_project.
    [[nodiscard]] RenderExecutionContext makeLiveContext(
        const RenderExecutionPolicy& policy) const;
    /// Nested SequenceClip target for `context` (snapshot or project).
    [[nodiscard]] static Timeline* resolveSequence(
        const RenderExecutionContext& context, const SequenceClip& clip);
    /// Segment-cache config hash for `timeline` under `context`.
    [[nodiscard]] static uint64_t configHashFor(
        const RenderExecutionContext& context, const Timeline& timeline,
        int64_t tick, uint32_t renderFlags);
    /// configHashFor the bound m_timeline (UI-thread live model, or an
    /// export service's bound snapshot). m_timeline must be non-null.
    [[nodiscard]] uint64_t boundConfigHash(int64_t tick, uint32_t renderFlags) const;

    std::shared_ptr<CachedFrame> compositeFrameImpl(
        int64_t tick, uint32_t outW, uint32_t outH,
        bool scrubMode, bool isNestedRecursion, bool stillMode,
        std::optional<ResolutionTier> tierOverride,
        const RenderExecutionContext& context,
        RenderResultStatus* exceptionStatus = nullptr);

    // compositeFrameImpl stages, in the order it runs them
    // (CompositeServiceFrameStages.cpp). FrameState
    // (CompositeServiceFrameState.h) carries the request between them. A
    // FrameAnswer is the frame to return (null is an answer too);
    // std::nullopt means "go on to the next stage".
    struct FrameState;
    using FrameAnswer = std::optional<std::shared_ptr<CachedFrame>>;
    void consumeCacheInvalidation(FrameState& r);
    [[nodiscard]] FrameAnswer serveSegmentCache(FrameState& r);
    void warmNewShotClips(FrameState& r);
    void logPipelineConfigOnce(const FrameState& r);
    [[nodiscard]] FrameAnswer serveCompositeLru(FrameState& r);
    void resolveLayers(FrameState& r);
    [[nodiscard]] FrameAnswer answerIncompleteFrame(FrameState& r);
    void reportLayers(FrameState& r);
    [[nodiscard]] FrameAnswer serveStaticComposite(FrameState& r);
    [[nodiscard]] FrameAnswer servePassthroughLayer(FrameState& r);
    [[nodiscard]] std::shared_ptr<CachedFrame> compositeOnGpu(FrameState& r);

    // Layer building (extracted to CompositeServiceLayerBuild.cpp)
    std::vector<LayerInfo> buildLayersForFrame(int64_t tick, uint32_t outW, uint32_t outH,
                                                bool scrubMode, bool playbackNonBlocking,
                                                ResolutionTier requestTier, bool stillMode,
                                                const RenderExecutionContext& context,
                                                int& clipsAtTick,
                                                int& resolvedClipsAtTick,
                                                bool perfLog,
                                                bool& gpuSpineUsedThisFrame);

    // Per-clip-type layer builders (extracted to reduce CompositeServiceLayerBuild.cpp)
    FrameResult resolveMediaFrame(MediaHandle handle, int64_t frameNumber,
                                  ResolutionTier tier, bool scrubMode,
                                  bool forceFullResolution,
                                  bool exactCacheOnly = false,
                                  bool stillMode = false,
                                  bool gpuSourceConvert = false) const;
    // Lazily opens / search-resolves a VideoClip's media handle. skipClip=true
    // means the caller should skip the clip; a 0 return with skipClip=false
    // means an async open is still pending (proceed to sticky-frame fallback).
    uint64_t resolveVideoClipHandle(VideoClip* videoClip, bool playbackNonBlocking,
                                    bool forceFullResolution,
                                    bool& skipClip,
                                    RenderExecutionOutcome* outcome = nullptr);
    // buildLayersForFrame helpers (CompositeServiceLayerBuild.cpp).
    // Lazily opens a still ImageClip's media handle; 0 = skip the clip
    // (offline, missing pool, or an async open still pending).
    uint64_t resolveImageClipHandle(ImageClip* imageClip, bool playbackNonBlocking,
                                    bool forceFullResolution,
                                    RenderExecutionOutcome* outcome);
    static void reportPngPuppetFailure(PngPuppetClip* puppetClip, int64_t tick,
                                       RenderExecutionOutcome& outcome);
    // No usable frame this tick: substitute the clip's (or its character's)
    // last good frame. Returns false when the layer must be skipped.
    bool applyStickyFrameFallback(Clip* clip, int64_t tick,
                                  int64_t temporalPrimaryFrameNum,
                                  int64_t maxSourceDistance,
                                  std::shared_ptr<CachedFrame>& frame,
                                  bool& sourceFallbackPending);
    void recordStickyFrame(Clip* clip, const std::shared_ptr<CachedFrame>& frame);
    // Drop sticky frames for clips/characters absent from this frame.
    void pruneStickyFrameCaches();
    // Point `layer` at a GPU-resident decoded frame and register CUDA
    // zero-copy textures in the GPU texture cache for dirty-tracking.
    void bindGpuResidentFrame(LayerInfo& layer,
                              const std::shared_ptr<CachedFrame>& frame);
    void applyClipCropAndRotation(LayerInfo& layer, Clip* clip,
                                  bool isPreRenderedSpine,
                                  uint32_t outW, uint32_t outH);

    // Renders a nested SequenceClip to a clean CPU BGRA frame via a recursive
    // composite of its inner timeline. Returns null when the clip references no
    // valid inner sequence. Recursion uses a child execution context and does
    // not alter the service's bound timeline.
    std::shared_ptr<CachedFrame> buildSequenceClipFrame(
        SequenceClip* seqClip, int64_t localTick,
        uint32_t outW, uint32_t outH, bool scrubMode,
        ResolutionTier requestTier, bool stillMode,
        const RenderExecutionContext& context);
#ifdef ROUNDTABLE_HAS_SPINE
    // Result of building a live SpineClip layer: either a CPU `frame` or a GPU
    // zero-copy descriptor (when gpuSpineZeroCopy is set).
    struct SpineLayerResult {
        std::shared_ptr<CachedFrame> frame;
        bool                  gpuSpineZeroCopy = false;
        VkDescriptorImageInfo gpuSpineDescriptor{};
        std::shared_ptr<void> gpuSpineOwner;
        uint32_t              gpuSpineW = 0;
        uint32_t              gpuSpineH = 0;
        bool                  cpuSpineRendered = false;
    };
    // Live Spine evaluation (GPU-first, CPU fallback) for one SpineClip.
    // Renders into the returned frame / zero-copy descriptor and sets
    // gpuSpineUsedThisFrame. Each character identity owns a persistent GPU
    // surface, so multiple layers never alias one mutable framebuffer.
    SpineLayerResult buildSpineClipLayer(
        SpineClip* spineClip, int64_t tick, int64_t localTick,
        uint32_t outW, uint32_t outH,
        uint32_t simultaneousAssetInstance,
        bool& gpuSpineUsedThisFrame, float sx,
        RenderExecutionOutcome* outcome);
#endif

    // GPU compositing path (delegates to CompositeEngine)
    std::shared_ptr<CachedFrame> tryCompositeOnGpu(const std::vector<LayerInfo>& layers,
                                                     uint32_t outW, uint32_t outH,
                                                     int64_t tick, bool scrubMode,
                                                     bool perfLog,
                                                     std::chrono::high_resolution_clock::time_point perfT0,
                                                     std::chrono::high_resolution_clock::time_point& perfTlayers,
                                                     int& effectLayerCount, int& effectPassCount,
                                                     int& transitionCount,
                                                     const RenderExecutionContext& context,
                                                     const ::CompositeCacheKey& cacheKey,
                                                     bool isNestedRecursion = false);

    [[nodiscard]] std::shared_ptr<Compositor> renderCompositor(uint32_t width, uint32_t height);
    [[nodiscard]] std::shared_ptr<EffectProcessor> renderEffectProcessor(uint32_t width, uint32_t height);
    [[nodiscard]] std::shared_ptr<TransitionRenderer> renderTransitionRenderer(uint32_t width, uint32_t height);
    [[nodiscard]] std::shared_ptr<SpineRenderer> renderSpineRenderer(
        uint32_t width, uint32_t height,
        const std::string& contentKey = std::string{});
    [[nodiscard]] std::shared_ptr<Nv12Converter> renderNv12Converter(uint32_t width, uint32_t height);

    // Phase 4.2 — dedicated decoder for the export 16F passthrough, reused
    // across frames of the same source (reopened on path change).  Separate
    // from the MediaPool decoders (which serve the 8-bit path); only ever
    // touched on the compositor thread by tryBuild16fPassthrough.
    std::unique_ptr<VideoDecoder> m_passthroughDecoder;
    std::string                   m_passthroughDecoderPath;
    int64_t                       m_passthroughLastFrame{-1};  // sequential-decode cursor

    // External dependencies (non-owning)
    Timeline*  m_timeline{nullptr};
    MediaPool* m_mediaPool{nullptr};
    MediaSourceService* m_mediaSources{nullptr};
    ModelManager* m_modelManager{nullptr};
    Project* m_project{nullptr};
    ShotPresetManager* m_shotPresetManager{nullptr};
    const SnapshotPublisher* m_snapshotPublisher{nullptr};
    std::shared_ptr<const RenderSnapshot> m_boundSnapshot;   // export services

    // Optional per-consumer mutable GPU helpers. Declared before m_engine so
    // the engine is destroyed first and cannot retain resolver pointers into
    // an already-destroyed resource bundle.
    std::unique_ptr<RenderGpuResources> m_renderGpuResources;

    // Composite engine (owns GPU compositing pipeline)
    std::unique_ptr<CompositeEngine> m_engine;

    bool m_isCompositing{false};

    // Also protects Spine cache lookup, mutation and destruction by the UI.
    // A render retains borrowed engines for this whole lock.
    mutable std::recursive_mutex m_compositeMutex;
    // What is held between frames: the last good composite, the static-stack
    // composite (stacked PNGs, cached tier-list states) and the settle clock.
    // Thread-safe on its own; see CompositeHold.h.
    CompositeHold m_hold;
    std::atomic<uint64_t> m_staticCompositeHits{0};

    // The tier a cached composite is keyed under: Full when forcing full
    // resolution (export / full-res preview) so an export never reuses a
    // reduced-tier playback frame (which decoded its layers at lower res →
    // visibly softer), otherwise the live playback tier.  Render and consult
    // both use this, so the two only ever match at equal decode quality.
    [[nodiscard]] ResolutionTier effectiveCacheTier() const noexcept {
        return forceFullResolution() ? ResolutionTier::Full : playbackTier();
    }

    // §4.6 slice 2c: composited-output cache (in-memory, own byte budget).
    // Produced/consumed only by the compositor, so it lives here.  Entries are
    // configHash-gated, so a stale sequence's frames silently miss / get
    // replaced — no explicit clear on timeline/project switch needed.
    std::unique_ptr<SegmentRenderCache> m_segmentRenderCache;
    // 2c-read consult gate (default ON — runtime-verified; count()==0 fast-out
    // keeps a cold cache free).  Kept as a kill switch.
    std::atomic<bool> m_segmentCacheReadEnabled{true};

    // Measured per-frame composite cost (ms), keyed by frame-aligned tick, for
    // the render bar's measured-cost classification.  Written on the fresh-
    // composite hot path (one cheap store), read by the bar on refresh.  A
    // rolling estimate — not cleared on edits (cost barely moves), bounded so
    // it can't grow without limit.
    void recordFrameCost(int64_t tick, float ms);
    mutable std::mutex                  m_frameCostMtx;
    std::unordered_map<int64_t, float>  m_frameCostMs;
    static constexpr size_t             kMaxFrameCostEntries = 100000;
    // Debug tallies: frames served from cache / size-rejected / key-missed.
    std::atomic<uint64_t> m_segCacheHits{0};
    std::atomic<uint64_t> m_segCacheSizeMiss{0};
    std::atomic<uint64_t> m_segCacheKeyMiss{0};
    std::atomic<uint64_t> m_segCacheWrites{0};

    // Phase B: CachePolicy coordinator (non-owning pointer).  Wired by
    // App::createMainWindow after CompositeService is constructed.  May
    // be null in tests and during early startup.
    CachePolicy* m_cachePolicy{nullptr};

    std::atomic<bool> m_cacheInvalidateRequested{false};
    // Live preview cache identity. Pixel-affecting editor mutations flow
    // through requestCacheInvalidation(); immutable export snapshots use their
    // captured editVersion instead. This keeps the per-frame LRU key O(1).
    std::atomic<uint64_t> m_liveCacheGeneration{1};

    // Track active clip IDs for shot-boundary detection.
    // Mutated from BOTH the FrameProducer thread (compositeFrame /
    // prewarmUpcomingShots, under m_compositeMutex) AND the RenderQueue
    // prewarm worker (doPrewarmPlaybackResources, under m_openMediaHandlesMutex).
    // Those are DIFFERENT mutexes, so they don't exclude each other — a
    // concurrent move-assign/clear here corrupted the hash set's heap nodes
    // (0xC0000374). This dedicated mutex guards EVERY access; keep it the
    // innermost lock (never acquire another mutex while holding it).
    mutable std::mutex           m_lastActiveClipIdsMutex;
    std::unordered_set<uint64_t> m_lastActiveClipIds;

    // ── Timeline lookahead prewarm ────────────────────────────────────
    // prewarmUpcomingShots() is called from TWO threads under TWO
    // DIFFERENT mutexes: compositeFrame() (composite thread, holds
    // m_compositeMutex) and doPrewarmPlaybackResources() (prewarm thread,
    // holds m_openMediaHandlesMutex).  Every container below is mutated
    // inside that function, so without its own lock the two callers race
    // — the exact unordered_set heap-corruption pattern (0xC0000374) that
    // m_lastActiveClipIds had.  This mutex serializes the whole scan; the
    // function try-locks and returns when the other thread is already
    // scanning (the scan is throttled + idempotent, so skipping is
    // correct).  Lock order: {m_compositeMutex | m_openMediaHandlesMutex}
    // → m_lookaheadMutex → m_lastActiveClipIdsMutex (innermost).
    std::mutex m_lookaheadMutex;
    // clip IDs whose decoders have already been proactively prewarmed
    // (file opened + first frame prefetch scheduled) ahead of their
    // timeline-in.  Cleared at shot boundary / reset.
    std::unordered_set<uint64_t> m_prewarmedClipIds;
    // clip IDs whose first ~0.5s of frames have been re-scheduled once the
    // clip became IMMINENT (within kHeadWarmTicks of the playhead).  The
    // early m_prewarmedClipIds pass fires ~2s out, when those head frames sit
    // far from the playhead and get evicted from the bounded prefetch queue by
    // nearer (currently-playing) frames — so only the single urgent frame 0
    // survives and the rest of the clip head is cold when the playhead
    // arrives.  Re-scheduling when imminent lands the head frames near the
    // playhead, where they survive the queue and warm before the cut.  Cleared
    // at shot boundary / reset alongside m_prewarmedClipIds.
    std::unordered_set<uint64_t> m_headWarmedClipIds;
    // Throttle: only scan the lookahead window every ~100ms during playback.
    std::chrono::steady_clock::time_point m_lastLookaheadScan{};
    // Last tick value passed to prewarmUpcomingShots.  Used to detect
    // playhead jumps (seek, scrubber release, JKL direction change) so
    // the throttle can be bypassed when the tick has moved by more than
    // continuous playback would produce within the throttle window.
    // Without this, a seek that lands right before a cut loses lookahead
    // coverage and the empty-sentinel path fires at the cut.
    int64_t m_lastLookaheadTick{INT64_MIN};

    // ── Sticky per-clip last-good-frame fallback ──────────────────────
    // When a clip is on-screen but its newest frame hasn't been decoded
    // yet (e.g. Spine skeleton still loading, first loop wrap after
    // scrub), the compositor used to drop the layer entirely — causing
    // visible 100-300ms "character vanishes" / "background renders but
    // character comes in late" pop-in.  Instead we keep the previous
    // good frame displayed until a fresh one arrives.  Map is cleared
    // on reset() and pruned when clip IDs go out of the active set.
    std::unordered_map<uint64_t, std::shared_ptr<CachedFrame>> m_stickyLastClipFrame;
    // Character-level sticky fallback — keyed by a string formed from
    // (characterName|outfit|animation) for SpineClips or by mediaPath
    // for VideoClips.  Used when a BRAND NEW clip (never rendered yet,
    // so no per-clipId sticky exists) starts playing but its frames
    // aren't cached.  Because the video file backing this clip is the
    // same as the file that backed the previous shot of the same
    // character, reusing that frame eliminates the "Modernia vanishes
    // for 13 frames while Spine skeleton loads" and "scrub + play shows
    // black character for 200ms" artefacts.
    std::unordered_map<std::string, std::shared_ptr<CachedFrame>> m_stickyLastCharFrame;

    // Reentrancy depth of buildLayersForFrame (nested SequenceClips composite
    // recursively). The sticky-cache prune may only run at depth 1 (the
    // top-level frame). Active clip IDs / character keys accumulate across the
    // whole nested build (cleared at depth-1 entry) so the top-level prune
    // keeps entries for clips inside nested sequences too. Touched only on the
    // composite thread under m_compositeMutex.
    int m_buildLayersDepth{0};
    std::unordered_set<uint64_t>    m_frameActiveClipIds;
    std::unordered_set<std::string> m_frameActiveCharKeys;

    // Open media handles (shared with preOpenVideoMedia)
    // Protected by its own mutex — the prewarm thread accesses this
    // concurrently with compositeFrame() on the FrameProducer thread.
    std::unordered_map<std::string, uint64_t> m_openMediaHandles;
    mutable std::mutex m_openMediaHandlesMutex;

    // ── Prewarm thread (Phase 2.A) ─────────────────────────────────────
    struct PrewarmRequest {
        int64_t  tick{0};
        uint32_t outW{0};
        uint32_t outH{0};
        /// Snapshot captured at enqueue (live service); the prewarm thread
        /// never reads the live timeline.
        std::shared_ptr<const RenderSnapshot> snapshot;
    };

    /// Background thread entry point — runs prewarm work off the UI thread.
    void prewarmThreadLoop();

    /// Actual prewarm implementation (moved to background thread).
    void doPrewarmPlaybackResources(int64_t tick, uint32_t outW, uint32_t outH,
                                    Timeline* timeline);

    WorkerThread m_prewarmThread;
    /// Bulk-open thread spawned by prewarm iteration (now tracked so
    /// shutdown can join it instead of leaving it detached).
    WorkerThread m_bulkOpenThread;
    std::mutex              m_prewarmMutex;
    std::condition_variable m_prewarmCv;
    PrewarmRequest          m_prewarmRequest{};
    bool                    m_prewarmPending{false};
    std::atomic<bool> m_compositorReady{false};
    std::atomic<bool> m_destroying{false};

    bool m_gpuDisplayMode{false};
    std::atomic<bool> m_shutdown{false};

    // Distinct from m_shutdown: this guards CompositeService::shutdown()
    // itself against re-entry, so the prewarm-thread join + container
    // teardown don't run twice (which would be wrong even though every
    // individual step is idempotent — we don't want to log "shutdown
    // complete" twice, and using m_shutdown for the guard would let
    // requestShutdown() falsely satisfy it).
    std::atomic<bool> m_shutdownDone{false};

    // Playback resolution tier (set via setPlaybackTier, read in compositeFrame).
    // Default Half matches the dropdown default (1/2) and the source monitor.
    std::atomic<uint8_t> m_playbackTier{static_cast<uint8_t>(ResolutionTier::Half)};

    // Force Full resolution override — set by ExportPanel before compositing
    // preview or export frames so characters and video render at full quality
    // regardless of the playback tier dropdown.  Does NOT affect Program/Source
    // Monitor previews (they use the normal playbackTier path).
    std::atomic<bool> m_forceFullResolution{false};

    // Alpha export override — set by ExportPanel for the duration of an alpha
    // export so the GPU compositor emits straight-alpha (transparent) output.
    std::atomic<bool> m_exportAlpha{false};

    // Rolling per-second playback perf summary (auto-emitted to perf_log.txt)
    struct PlaybackPerfWindow {
        std::chrono::steady_clock::time_point windowStart{};
        int    frameCount{0};
        int    slowFrameCount{0};      // > 33ms
        int    veryslowFrameCount{0};  // > 50ms
        double totalMs{0.0};
        double maxMs{0.0};
        int    layerSum{0};
        int    gpuHitSum{0};
        int    uploadSum{0};
        int    effectPassSum{0};
        int    transitionSum{0};
    };
    PlaybackPerfWindow m_perfWindow;

#ifdef ROUNDTABLE_HAS_SPINE
    std::unordered_map<std::string, std::shared_ptr<SpineSharedData>> m_spineSharedCache;
    std::unordered_map<std::string, std::vector<std::string>> m_animNameCache;
    /// Renderers whose atlas set has been prepared by this service. The exact
    /// key includes output size and character identity; the weak lease also
    /// guards against an LRU-evicted renderer later reusing an address.
    std::unordered_map<SpineRendererCacheKey, std::weak_ptr<SpineRenderer>,
                       SpineRendererCacheKeyHash>
        m_gpuSpinePreparedRenderers;
    /// Tick of the previous top-level buildLayersForFrame. When the current
    /// build repeats this tick, the playhead is parked (paused) and we are
    /// re-compositing a STATIC frame — e.g. during a transform-handle drag.
    /// On such frames the GPU Spine layer is read back into a stable frame so
    /// it no longer aliases the transient shared FBO and populates the sticky
    /// last-good cache (fixes "character vanishes when resizing, returns on
    /// play"). During playback the tick advances every frame, so zero-copy is
    /// preserved.
    std::unordered_map<uint64_t, std::unique_ptr<SpineCPUState>> m_spineCache;
    // Sticky last-good pre-rendered frame per Spine clip.
    // Prevents source switching (pre-rendered video <-> live Spine) when
    // tryGetFrame misses during non-blocking playback.
    std::unordered_map<uint64_t, std::shared_ptr<CachedFrame>> m_lastPreRenderedSpineFrame;

    mutable std::mutex m_spinePendingMutex;
    std::unordered_set<std::string> m_spinePendingKeys;
    std::vector<std::future<void>> m_spineLoadFutures;

    // Shared GPU atlas pages by spine char key.  Written from the background
    // loader and the producer thread, cleared by reset()/shutdown() while the
    // device is alive (never routed through queued UI lambdas, which can
    // outlive GPU teardown at exit).
    mutable std::mutex m_spineGpuPagesMutex;
    std::unordered_map<std::string, std::vector<std::shared_ptr<Texture>>>
        m_spineGpuPages;

    std::unique_ptr<AnimationVideoCache> m_animVideoCache;

    SpineLoadCallback m_spineLoadScheduler;
#endif
};

} // namespace rt
