/*
 * App.cpp — Application init and subsystem ownership.
 *
 * Step 26: Main Window & Workspace
 */

#include "App.h"
#include "MainWindow.h"
#include "ShortcutManager.h"
#include "panels/monitors/ProgramMonitor.h"
#include "panels/export/ExportPanel.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "CompositeService.h"
#include "Theme.h"

#include "command/CommandStack.h"
#include "edit/EditSession.h"
#include "project/Project.h"
#include "audio/AudioEngine.h"
#include "decode/VideoDecoder.h"
#include "playback/AVSyncClock.h"
#include "playback/MediaPool.h"
#include "playback/MediaSourceService.h"
#include "cache/CachePolicy.h"
#include "cache/CachePolicy.h"
#include "cache/FrameCache.h"
#include "cache/SegmentRenderCache.h"
#include "cache/DiskFrameCache.h"
#include "playback/PlaybackController.h"
#include "timeline/Timeline.h"

#ifdef ROUNDTABLE_HAS_SPINE
#include "spine/ModelManager.h"
#endif

#include "GpuContext.h"
#include "ShutdownPhases.h"
#include "HardwareDiagnostics.h"
#include "PerformanceProfile.h"
#include "CrashHandler.h"
#include "HangWatchdog.h"

#include "QtHelpers.h"
#include "MediaTaskQueue.h"

#include "Settings.h"
#include <QApplication>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDesktopServices>
#include <QDir>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace rt {

namespace {

/// Starts a new undo merge window at the beginning of every user gesture
/// (CommandStack::sealMerge). A drag still merges into one step because its
/// moves arrive between one press and the next; two separate edits of the
/// same property no longer fuse into one Ctrl+Z.
class UndoGestureSealer final : public QObject
{
public:
    explicit UndoGestureSealer(CommandStack* stack) : m_stack(stack) {}

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        switch (event->type()) {
        case QEvent::MouseButtonPress: {
            // Trim/slip/slide drags group their commands in a macro that
            // closes on mouse RELEASE. If that release never arrived (focus
            // stolen, grab lost mid-drag) the macro stayed open and every
            // later edit, in any panel, was folded into it — one Ctrl+Z then
            // reverted all of them. A fresh single-button press with no
            // dialog/popup up means that gesture is over: close it.
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (m_stack->isMacroActive() && mouse->buttons() == mouse->button()
                && !QApplication::activeModalWidget()
                && !QApplication::activePopupWidget()) {
                spdlog::warn("Undo: closing an undo group left open by an "
                             "interrupted drag");
                while (m_stack->isMacroActive()) m_stack->endMacro();
            }
            m_stack->sealMerge();
            break;
        }
        case QEvent::MouseButtonDblClick:
        case QEvent::TabletPress:
        case QEvent::TouchBegin:
            m_stack->sealMerge();
            break;
        case QEvent::KeyPress:
            // Holding a key (auto-repeat nudge) stays one gesture.
            if (!static_cast<QKeyEvent*>(event)->isAutoRepeat())
                m_stack->sealMerge();
            break;
        default:
            break;
        }
        return QObject::eventFilter(watched, event);
    }

private:
    CommandStack* m_stack;
};

/// Query installed physical RAM (bytes).  Returns 0 on failure.
size_t queryTotalPhysicalRam()
{
#ifdef _WIN32
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms))
        return static_cast<size_t>(ms.ullTotalPhys);
#endif
    return 0;
}

/// Compute the in-memory FrameCache budget.
/// Target: ~33% of installed RAM, clamped 4–24 GB.  Short character
/// loops at Half tier need ~1.5 GB per 200-frame clip; this budget
/// ensures 10+ loops stay fully cached with no LRU thrashing.
size_t computeFrameCacheBudget()
{
    const size_t totalRam = queryTotalPhysicalRam();
    constexpr size_t kGiB = 1024ull * 1024ull * 1024ull;
    constexpr size_t kMin = 4  * kGiB;
    constexpr size_t kMax = 24 * kGiB;
    if (totalRam == 0) return 12 * kGiB;
    size_t budget = totalRam / 3;         // 33%
    return std::clamp(budget, kMin, kMax);
}

/// Compute the SegmentRenderCache budget (§4.6).  Holds full-canvas
/// composited BGRA frames (~8 MB each at 1080p), so the 512 MB default only
/// covers ~2 s of pre-rendered range.  Target ~15% of RAM, clamped 2–8 GB,
/// so a "Render In to Out" of a normal-length range survives without LRU
/// evicting the head before playback reaches it.  Kept well below the
/// FrameCache's 33% so the two don't fight over RAM.
size_t computeSegmentCacheBudget()
{
    const size_t totalRam = queryTotalPhysicalRam();
    constexpr size_t kGiB = 1024ull * 1024ull * 1024ull;
    constexpr size_t kMin = 2 * kGiB;
    constexpr size_t kMax = 8 * kGiB;
    if (totalRam == 0) return 4 * kGiB;
    size_t budget = totalRam * 15 / 100;  // 15%
    return std::clamp(budget, kMin, kMax);
}

/// Compute the DiskFrameCache budget.  Disk is much cheaper than RAM,
/// but a huge cache triggers expensive full-directory rescans during
/// LRU enforcement (recursive_directory_iterator + sort + rebuild
/// index on every overflow).  Keep it modest.
size_t computeDiskFrameCacheBudget()
{
    constexpr size_t kGiB = 1024ull * 1024ull * 1024ull;
    return 8 * kGiB;
}

} // namespace

App* App::s_instance = nullptr;

App::App()
{
    s_instance = this;
}

App::~App()
{
    auto& sm = ShutdownManager::instance();

    // Tell the crash handler we are intentionally shutting down.  Any
    // background-thread access violation that fires from this point on
    // is treated as a benign teardown race: the SEH path still writes
    // the dump + log, but it does NOT write crash_marker.txt — so the
    // next launch does not pop a spurious "last session crashed"
    // recovery dialog at the user.  See CrashHandler::notifyShutdownStarted.
    CrashHandler::notifyShutdownStarted();
    // Teardown blocks the UI thread for long stretches by design.
    HangWatchdog::stop();
    spdlog::info("App::~App() — Phase 1: stopping threads");

    // Phase 1: Stop all background threads.
    // A10: explicitly stop the PlaybackScheduler (clock + producer +
    // presenter threads) so they can't call into the CompositeService
    // while MainWindow's widget tree is torn down in Phase 3.  The
    // presenter and producer hold callback lambdas that capture
    // CompositeService pointers; without an explicit stop here the
    // join would happen as a side-effect of ProgramMonitor's
    // destructor late in Phase 3.
    sm.advanceTo(ShutdownPhase::Phase1_StopThreads);
    MediaTaskQueue::instance().shutdown();
    // Drop any half-finished edit without touching the model: the project is
    // destroyed before the widgets whose gesture handles would otherwise
    // try to cancel (rewind) into it.
    if (m_editSession) m_editSession->abandon();
    if (m_mainWindow) {
        // Export owns an isolated CompositeService but borrows MediaPool,
        // model, and GPU dependencies. Join its worker and destroy that
        // session before shutting down the live compositor or those owners.
        if (auto* ep = m_mainWindow->exportPanel())
            ep->shutdownExportRendering();

        if (auto* tw = m_mainWindow->timelineWorkspace()) {
            if (auto* pm = tw->programMonitor())
                pm->stopPlaybackPipeline();

            // Fully shut down the CompositeService NOW (Phase 1), not
            // later in Phase 3 via its destructor.  Two reasons:
            //
            // 1. Sets m_shutdown so any compositeFrame() call triggered
            //    by a Qt destroyed() signal during Phase-3 deleteChildren
            //    returns nullptr immediately instead of running on
            //    partially-destroyed state.  (The original requestShutdown
            //    fix for the +0x3DE88B AV — preserved by shutdown(), which
            //    sets the same flag.)
            //
            // 2. CompositeEngine::shutdown() clears m_gpuTexCache and
            //    m_compositeLru, which transitively hold shared_ptr<Texture>
            //    issued by MediaPool's PrefetchTexturePool.  If we leave
            //    this until ~CompositeService runs in Phase 3, MediaPool
            //    (and its pool) is already gone — the shared_ptr deleter
            //    fires into a freed unordered_map and AVs.  That was the
            //    +0x3E1EBB crash (rt::makePooledTexture's lambda hitting
            //    a destroyed std::_Hash<…PoolKey…>).
            //
            // shutdown() is idempotent; the later ~CompositeEngine call
            // from ~CompositeService is a safe no-op.
            tw->shutdownCompositeServices();
        }
    }
    if (m_audioEngine) m_audioEngine->shutdown();
    m_scanThread.stop();

    spdlog::info("App::~App() — Phase 2: disconnecting signals");
    // Phase 2: Disconnect cross-component signals
    sm.advanceTo(ShutdownPhase::Phase2_Disconnect);
    // The widget tree (destroyed in Phase 3) holds non-owning MediaPool
    // pointers, and ~TimelineWorkspace clears its media-opened callback
    // through its pointer — a use-after-free once the pool is gone (the
    // recurring exit AV in MediaPool::setOnMediaOpened). Detach while the
    // pool is still alive; setMediaPool also joins the workspace's warmups.
    if (m_mainWindow) {
        if (auto* tw = m_mainWindow->timelineWorkspace())
            tw->setMediaPool(nullptr);
        m_mainWindow->setMediaPool(nullptr);
    }
    // Keep the detached services alive through deleteChildren: panel
    // destructors may still release an audition, handle or frame lease.
    spdlog::info("App::~App() — Phase 3: destroying widget tree");
    // Phase 3: Destroy Qt widget tree
    sm.advanceTo(ShutdownPhase::Phase3_DestroyQt);
    m_mainWindow.reset();
    m_playbackController.reset();
    m_syncClock.reset();
    m_audioEngine.reset();
    m_mediaSourceService.reset();
    m_mediaPool.reset();
    // Release the shared hardware decoder contexts before GPU teardown.
    shutdownHardwareDecoders();

    spdlog::info("App::~App() — Phase 4: destroying GPU resources");
    // Phase 4: Destroy GPU resources
    sm.advanceTo(ShutdownPhase::Phase4_DestroyGpu);
    GpuContext::get().shutdown();

    // Final cleanup
    m_modelManager.reset();
    m_shortcutManager.reset();
    // The filter points at the stack: remove it first.
    if (m_undoGestureSealer && qApp)
        qApp->removeEventFilter(m_undoGestureSealer.get());
    m_undoGestureSealer.reset();
    m_editSession.reset();   // unregisters from the stack, so it goes first
    m_commandStack.reset();
    m_timeline.reset();

    sm.advanceTo(ShutdownPhase::Phase5_Done);
    logCleanShutdown();   // crash_log.txt: "=== SESSION END === clean shutdown ..."

    if (s_instance == this)
        s_instance = nullptr;

    spdlog::info("App::~App() — Phase 5: done");
}

bool App::init()
{
    if (m_initialized) return true;

    spdlog::info("App::init() — creating core subsystems");

    // ── Apply the single dark theme ─────────────────────────────────────
    Theme::apply();

    // ── Hardware decode preference ──────────────────────────────────────
    {
        auto s = rt::appSettings();
        int mode = s.value("HardwareDecodeMode", 0).toInt();
        setForceSoftwareDecode(mode == 1);
        spdlog::info("App: hardware decode mode = {} ({})",
                     mode, mode == 1 ? "software-only" : "auto (prefer GPU)");
    }

    // ── Core subsystems ─────────────────────────────────────────────────
    m_timeline = std::make_unique<Timeline>();
    m_commandStack = std::make_unique<CommandStack>();
    // Undo steps find their sequence by id at undo time: the current
    // project's sequences, or the app's bare default timeline.
    m_editSession = std::make_unique<EditSession>(*m_commandStack);
    m_editSession->setSequenceResolver([this](uint64_t id) -> Timeline* {
        if (m_mainWindow) {
            if (Project* project = m_mainWindow->currentProject()) {
                for (size_t i = 0; i < project->sequenceCount(); ++i)
                    if (Timeline* seq = project->sequence(i); seq && seq->id() == id)
                        return seq;
            }
        }
        return m_timeline && m_timeline->id() == id ? m_timeline.get() : nullptr;
    });
    if (qApp) {
        m_undoGestureSealer = std::make_unique<UndoGestureSealer>(m_commandStack.get());
        qApp->installEventFilter(m_undoGestureSealer.get());
    }
    m_shortcutManager = std::make_unique<ShortcutManager>();
    m_audioEngine = std::make_unique<AudioEngine>();
    if (!m_audioEngine->initialize()) {
        spdlog::warn("App: AudioEngine failed to initialize — playback disabled");
    }

    // ── Cache policy (budgets + pressure + access/eviction policy) ──
    // One object, two sub-roles — see CachePolicy.h (merged from the
    // former CacheCoordinator + UnifiedCache).
    m_cachePolicy = std::make_unique<CachePolicy>();

    // ── AV sync clock (audio-driven master clock) ────────────────────
    m_syncClock = std::make_unique<AVSyncClock>();
    m_audioEngine->setSyncClock(m_syncClock.get());
    // ── Media pool (shared video decoders + frame cache) ────────
    {
        // Create FrameCache with a reasonable initial budget; the
        // CachePolicy will override it with a system-adaptive budget.
        auto frameCache = std::make_shared<FrameCache>(8ull * 1024 * 1024 * 1024);
        m_cachePolicy->setFrameCache(frameCache.get());
        m_mediaPool = std::make_unique<MediaPool>(std::move(frameCache));
    }

    // ── Disk frame cache (persistent second-level cache) ────────
    {
        auto diskCache = std::make_shared<DiskFrameCache>(
            std::filesystem::path(rt::userDataDir().toStdString()) / "cache/frames",
            8ull * 1024 * 1024 * 1024);  // initial budget, coordinator will adjust
        m_cachePolicy->setDiskCache(diskCache.get());
        m_mediaPool->setDiskCache(std::move(diskCache));
    }

    // ── MediaSourceService (shared facade over MediaPool) ──────────
    m_mediaSourceService = std::make_unique<MediaSourceService>(m_mediaPool.get());

    // ── Playback controller (transport logic) ───────────────────────
    m_playbackController = std::make_unique<PlaybackController>();
    m_playbackController->setTimeline(m_timeline.get());
    m_playbackController->setAudioEngine(m_audioEngine.get());
    m_playbackController->setSyncClock(m_syncClock.get());
    m_playbackController->setFrameRate(60.0);
    // \u2500\u2500 Model Manager \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500
#ifdef ROUNDTABLE_HAS_SPINE
    m_modelManager = std::make_unique<ModelManager>();
    // Start scan in background thread — UI can show while scanning proceeds
    const std::string bundledAssets =
        QDir::toNativeSeparators(rt::bundledAssetsDir()).toStdString();
    const std::string downloadedAssets =
        QDir::toNativeSeparators(rt::downloadedCharacterAssetsDir()).toStdString();
    m_scanThread.start("Character scan",
                       [this, bundledAssets, downloadedAssets](std::stop_token) {
        m_modelManager->scan(bundledAssets);
        m_modelManager->scanAdditional(downloadedAssets);
    });
#endif
    // ── GPU Context (Vulkan) ─────────────────────────────────────────────
    // Initialize early so subsystems can use GPU resources.
    // Surface is VK_NULL_HANDLE for now — the VulkanViewport will create
    // its own surface later and the device already picks a present queue.
    //
    // Skip GPU init when running in --capture-workspace mode — the capture
    // only needs dock widgets arranged, no rendering.  GPU init can hang
    // during headless capture (driver timeout, missing display, etc.).
    {
        bool capturing = false;
        for (const auto& arg : QCoreApplication::arguments()) {
            if (arg == QStringLiteral("--capture-workspace")) {
                capturing = true;
                break;
            }
        }
        if (!capturing || QCoreApplication::arguments().contains(QStringLiteral("--check-gpu"))) {
            if (!GpuContext::get().init()) {
                // Roundtable no longer has a CPU compositor.  Continuing here
                // creates a UI that can open projects but can never render a
                // frame, so fail startup honestly and let main() explain the
                // Vulkan requirement to the user.
                spdlog::critical("App: GPU context initialization failed; rendering is unavailable");
                return false;
            } else {
                // ── Hardware diagnostics ───────────────────────────────────
                // Scan loaded modules for known overlay/capture hooks and
                // classify the GPU (Pascal vs Turing+).  Results are
                // logged here; the user-facing advisory dialog fires
                // post-showMaximized() in createMainWindow.
                m_diagnosticsHooks = HardwareDiagnostics::scanLoadedHooks();
                const auto& gi = GpuContext::get().device().gpuInfo();
                m_diagnosticsGpu = HardwareDiagnostics::classifyGpu(
                    gi.vendorId, gi.deviceId, gi.name, gi.vramSize);
                HardwareDiagnostics::logAtStartup(m_diagnosticsGpu,
                                                  m_diagnosticsHooks);

                // ── Machine-adaptive performance profile ───────────────────
                // Classify the machine into a tier and install the active
                // PerformanceProfile, which scales the cache working set to the
                // hardware (capable machines keep more recent frames resident).
                // Single adaptive default — no opt-in mode.
                uint64_t totalRamBytes = 0;
#ifdef _WIN32
                {
                    MEMORYSTATUSEX ms{};
                    ms.dwLength = sizeof(ms);
                    if (GlobalMemoryStatusEx(&ms))
                        totalRamBytes = static_cast<uint64_t>(ms.ullTotalPhys);
                }
#endif
                const unsigned logicalCores = std::thread::hardware_concurrency();
                const auto tier = HardwareDiagnostics::classifyMachine(
                    m_diagnosticsGpu, totalRamBytes, logicalCores);
                spdlog::info("[HW-DIAG] Machine tier = {} (VRAM {} MB, RAM {} MB, {} cores)",
                             HardwareDiagnostics::machineTierName(tier),
                             m_diagnosticsGpu.vramBytes / (1024ull * 1024ull),
                             totalRamBytes / (1024ull * 1024ull),
                             logicalCores);
                setPerfProfile(PerformanceProfile::forMachine(
                    m_diagnosticsGpu.vramBytes, totalRamBytes, logicalCores,
                    m_diagnosticsGpu.hasStrictNvencSessionCap));

                // The CPU FrameCache + disk budgets were applied earlier (at
                // cache registration, before GPU VRAM was known); re-apply now
                // that the profile is installed so its tier-scaled values take
                // effect.  GPU texture-cache budgets are applied lazily on
                // first composite and already see the profile.
                if (m_cachePolicy) m_cachePolicy->reapplyBudgets();

                // Arm the GPU-resident prefetch decode path now that
                // GpuContext is up.  MediaPool was
                // constructed earlier (above) without access to GPU
                // resources, so it deferred allocating PrefetchTexturePool
                // until this call.
                if (m_mediaPool) m_mediaPool->onGpuContextReady();

                // Pay the NVDEC/CUDA cold-init cost once here so the first clip
                // doesn't.  Subsequent VideoDecoder::open(hw=true) calls
                // ref this cached context instead of creating a new one.
                prewarmHardwareDecoders();
            }
        } else {
            spdlog::info("App: skipping GPU init (--capture-workspace mode)");
        }
    }

    // System-adaptive FrameCache budget has been applied by
    // CachePolicy::setFrameCache().  Log it.
    m_cachePolicy->logBudgets();

    // Register NLE keyboard defaults
    m_shortcutManager->registerNLEDefaults();
    m_shortcutManager->loadFromSettings();

    m_initialized = true;
    spdlog::info("App::init() — core subsystems ready");
    return true;
}

bool App::createMainWindow()
{
    if (!m_initialized) {
        spdlog::error("App::createMainWindow() called before init()");
        return false;
    }

    spdlog::info("App::createMainWindow() — building UI");

    m_mainWindow = std::make_unique<MainWindow>();

    // A8: Install fatal-GPU-failure callback as soon as the MainWindow
    // exists.  Previously this was done just before showMaximized(), but
    // buildPanels()/applyDefaultLayout() can synchronously trigger Vulkan
    // work (program-monitor probe, thumbnail decode), and if that first
    // GPU work hits VK_ERROR_DEVICE_LOST the dialog wouldn't fire.
    {
        MainWindow* mw = m_mainWindow.get();
        GpuContext::get().setFatalFailureCallback([mw]() {
            if (!mw) return;
            QMetaObject::invokeMethod(mw, [mw]() {
                mw->showGpuFatalError();
            }, Qt::QueuedConnection);
        });
    }

    // Wire subsystems
    m_mainWindow->setTimeline(m_timeline.get());
    m_mainWindow->setCommandStack(m_commandStack.get());
    m_mainWindow->setShortcutManager(m_shortcutManager.get());
    m_mainWindow->setAudioEngine(m_audioEngine.get());
    m_mainWindow->setPlaybackController(m_playbackController.get());
    m_mainWindow->setMediaPool(m_mediaPool.get());
    m_mainWindow->setMediaSourceService(m_mediaSourceService.get());
#ifdef ROUNDTABLE_HAS_SPINE
    m_mainWindow->setModelManager(m_modelManager.get());
#endif

    m_mainWindow->buildPanels();
    m_mainWindow->buildMenuBar();
    m_mainWindow->applyDefaultLayout();

    // ── Handle --capture-workspace ──────────────────────────────────────
    // If launched with --capture-workspace <path>, save the layout and exit
    // before showing the window (used during publish to bundle the default
    // panel arrangement for new users).
    // Optional --load-preset <name> loads a saved workspace preset first.
    {
        QStringList args = QCoreApplication::arguments();
        int idx = args.indexOf("--capture-workspace");
        if (idx >= 0 && idx + 1 < args.size()) {
            QString outputPath = args[idx + 1];

            // If --load-preset was given, load that workspace preset first.
            int presetIdx = args.indexOf("--load-preset");
            if (presetIdx >= 0 && presetIdx + 1 < args.size()) {
                QString presetName = args[presetIdx + 1];
                spdlog::info("Loading workspace preset '{}'", presetName.toStdString());
                m_mainWindow->restoreWorkspacePreset(presetName);
            }

            spdlog::info("Capturing workspace layout to {}", outputPath.toStdString());
            m_mainWindow->saveWorkspaceToFile(outputPath);
            spdlog::info("Workspace captured — exiting");
            // Schedule a clean exit — can't return false because App
            // is partially constructed; use a zero-shot quit instead.
            QMetaObject::invokeMethod(QCoreApplication::instance(), "quit",
                                      Qt::QueuedConnection);
            return true;
        }
    }

    // (Fatal-GPU-failure callback was installed earlier — see A8 block
    // immediately after MainWindow construction.)

    m_mainWindow->showMaximized();

    // ── Hardware diagnostics advisory ─────────────────────────────────
    // If we detected overlay/capture hooks in our process, raise a
    // dismissable advisory dialog telling the user which app to
    // reconfigure.  Deferred to a singleShot so it appears after the
    // window has finished its initial paint pass — otherwise the dialog
    // can render before the main window has its final geometry and
    // appear in the wrong screen position.
    //
    // Suppressed if the user has previously checked "Don't show again"
    // and the hook set is identical to last time — if a new hook
    // appears (e.g. they installed OBS since the last warning) we
    // re-prompt.
    if (!m_diagnosticsHooks.empty()) {
        std::string hookKeyAccum;
        for (const auto& h : m_diagnosticsHooks)
            hookKeyAccum += h.moduleBaseName + ';';
#ifdef ROUNDTABLE_PORTABLE_EDITOR
        QSettings cfg(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("RoundtableMedia"),
#else
        QSettings cfg(QStringLiteral("RoundtableMedia"),
#endif
                      QStringLiteral("RoundtableNLE"));
        const QString dismissedKey =
            cfg.value(QStringLiteral("diagnostics/overlayWarningDismissedFor")).toString();
        if (dismissedKey != QString::fromStdString(hookKeyAccum)) {
            // Defer to a singleShot so the dialog appears after the
            // window has finished its first paint pass.  Captures only
            // `this`; the dialog reads from m_diagnosticsHooks directly.
            QTimer::singleShot(500, m_mainWindow.get(), [this]() {
                showOverlayAdvisoryDialog();
            });
        }
    }

    // Finish async model scan — by now the scan thread has been running
    // in parallel with UI construction so it's likely already done.
#ifdef ROUNDTABLE_HAS_SPINE
    if (m_scanThread.running()) {
        m_scanThread.join();
        spdlog::info("App: ModelManager scanned {} characters", m_modelManager->entries().size());
        // Re-set the model manager to refresh the character list
        if (m_mainWindow)
            m_mainWindow->setModelManager(m_modelManager.get());
    }
#endif

    // ── Wire CachePolicy + CachePolicy into CompositeService ───
    // Must happen after MainWindow builds panels (which creates
    // TimelineWorkspace → CompositeService → CompositeEngine).
    {
        auto* tw = m_mainWindow->timelineWorkspace();
        if (tw) {
            auto* cs = tw->compositeService();
            if (cs) {
                cs->setCachePolicy(m_cachePolicy.get());
                if (auto* src = cs->segmentRenderCache()) {
                    const size_t budget = computeSegmentCacheBudget();
                    src->setBudgetBytes(budget);
                    spdlog::info("SegmentRenderCache budget: {} MB",
                                 budget / (1024 * 1024));
                    // Disk persistence so pre-rendered segments survive a
                    // restart (content-addressed by configHash — safe across
                    // sessions).  Disk is cheap; cap generously but bounded so
                    // LRU scans stay quick.
                    src->enableDiskCache(
                        std::filesystem::path(rt::userDataDir().toStdString())
                            / "cache/segments",
                        16ull * 1024 * 1024 * 1024);
                }
            }
        }
        m_cachePolicy->logBudgets();
    }

    spdlog::info("App::createMainWindow() — UI ready");
    return true;
}

void App::showOverlayAdvisoryDialog()
{
    if (!m_mainWindow || m_diagnosticsHooks.empty()) return;

    QDialog dlg(m_mainWindow.get());
    dlg.setWindowTitle(QObject::tr("Compatibility advisory"));
    auto* layout = new QVBoxLayout(&dlg);

    auto* intro = new QLabel(
        QObject::tr(
            "<b>ROUNDTABLE detected one or more overlay or capture tools "
            "attached to this process.</b><br><br>"
            "These tools hook into the video pipeline and have been "
            "observed crashing exports on some hardware. If exports fail "
            "or the preview shows corruption, try the steps below."),
        &dlg);
    intro->setWordWrap(true);
    layout->addWidget(intro);

    for (const auto& h : m_diagnosticsHooks) {
        auto* row = new QLabel(
            QStringLiteral("<b>• %1</b> &nbsp; "
                           "<span style='color:#888'>(%2)</span>"
                           "<br>&nbsp;&nbsp;%3")
                .arg(QString::fromStdString(h.sourceApp))
                .arg(QString::fromStdString(h.moduleBaseName))
                .arg(QString::fromStdString(h.exclusionHint)),
            &dlg);
        row->setWordWrap(true);
        row->setTextInteractionFlags(Qt::TextBrowserInteraction);
        layout->addWidget(row);
    }

    auto* dontShow = new QCheckBox(
        QObject::tr("Don't show this again for the current set of detected tools"),
        &dlg);
    layout->addWidget(dontShow);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok, &dlg);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    layout->addWidget(buttons);

    dlg.setMinimumWidth(580);
    dlg.exec();

    if (dontShow->isChecked()) {
        std::string hookKey;
        for (const auto& h : m_diagnosticsHooks)
            hookKey += h.moduleBaseName + ';';
#ifdef ROUNDTABLE_PORTABLE_EDITOR
        QSettings cfg(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("RoundtableMedia"),
#else
        QSettings cfg(QStringLiteral("RoundtableMedia"),
#endif
                      QStringLiteral("RoundtableNLE"));
        cfg.setValue(QStringLiteral("diagnostics/overlayWarningDismissedFor"),
                     QString::fromStdString(hookKey));
    }
}

} // namespace rt
