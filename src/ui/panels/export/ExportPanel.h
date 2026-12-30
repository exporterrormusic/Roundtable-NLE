/*
 * ExportPanel — Export settings and render queue UI.
 *
 * Step 24: Export Pipeline
 *
 * Provides controls for configuring export settings (resolution, codec,
 * quality, output path) and monitoring render queue progress.
 *
 * Layout:
 * ┌──────────────────────────────────────────────────────────┐
 * │  PRESET   [YouTube 1080p ▼]                              │
 * │                                                          │
 * │  Resolution  [1920] x [1080]     FPS  [30 ▼]            │
 * │  Codec       [H.264 ▼]          Accel [NVENC ▼]         │
 * │  Quality     CRF [18───────]                             │
 * │                                                          │
 * │  Audio       [✓ Include]  Codec [PCM ▼]                  │
 * │  Container   [MP4 ▼]                                     │
 * │                                                          │
 * │  Output      [path/to/output.mp4        ] [Browse]       │
 * │                                                          │
 * │  [ Start Export ]  [ Cancel ]                             │
 * │                                                          │
 * │  ┌────────────────────────────────────────────────────┐  │
 * │  │  Progress: ████████░░░░░  62%  12.3 fps  ETA 45s  │  │
 * │  └────────────────────────────────────────────────────┘  │
 * │                                                          │
 * │  Queue:                                                  │
 * │  ✓ Job 1 — output_01.mp4 — Complete                     │
 * │  ► Job 2 — output_02.mp4 — Running 62%                  │
 * │  ○ Job 3 — output_03.mp4 — Queued                       │
 * └──────────────────────────────────────────────────────────┘
 */

#pragma once

#include "Encoder.h"
#include "AudioMixdown.h"
#include "PictureThread.h"
#include "RenderQueue.h"
#include "timeline/TimelineObserver.h"

#include <QCheckBox>
#include <QComboBox>
#include <QElapsedTimer>
#include <QGroupBox>
#include <QImage>

#include <atomic>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <functional>
#include <memory>

class QToolButton;
class QAction;
class QSplitter;

namespace rt {

class Project;
class Timeline;
class ExportMiniTimeline;
class ExportRenderExecutor;
class ExportRenderSession;
class PlaybackController;
class AudioEngine;
class CommandStack;
class CollapsibleSection;
class ToggleSwitch;

/// Export panel — configure and launch video/audio exports.
class ExportPanel : public QWidget, public TimelineObserver
{
    Q_OBJECT

public:
    explicit ExportPanel(QWidget* parent = nullptr);
    ~ExportPanel() override;

    /// True while the render queue worker thread is processing a job.
    /// Used by MainWindow::closeEvent to prompt before tearing down the
    /// app and silently cancelling the user's export.
    [[nodiscard]] bool isExporting() const noexcept;

    /// Permanently stop the queue and release its isolated renderer before
    /// application-owned media/GPU services are destroyed. Idempotent; the
    /// destructor calls this as a fallback.
    void shutdownExportRendering();

    // ── Configuration ───────────────────────────────────────────────────

    /// Set the timeline used for rendering.
    void setTimeline(Timeline* timeline);
    void setProject(Project* project);

    /// Build and return the current export job config from UI state.
    [[nodiscard]] ExportJobConfig buildJobConfig() const;

    /// Renders a composited frame at a given tick. Runs on the preview's own
    /// thread, so it must not touch widgets or the live timeline.
    using PreviewCallback = std::function<std::shared_ptr<struct CachedFrame>(int64_t tick, uint32_t w, uint32_t h, bool scrub)>;
    void setPreviewCallback(PreviewCallback cb);

    /// Production export renderer.  Unlike PreviewCallback, every invocation
    /// carries the immutable queue-time project graph and captured alpha mode;
    /// it must never consult ExportPanel's current live timeline/project.
    using ExportFrameCallback = std::function<std::shared_ptr<struct CachedFrame>(
        const std::shared_ptr<const ExportRenderSnapshot>& snapshot,
        int64_t tick, uint32_t w, uint32_t h, bool scrub, bool preserveAlpha)>;
    void setExportFrameCallback(ExportFrameCallback cb);
    using ExportResultCallback = std::function<RenderResult(
        const std::shared_ptr<const ExportRenderSnapshot>& snapshot,
        int64_t tick, uint32_t w, uint32_t h, bool scrub, bool preserveAlpha)>;
    void setExportResultCallback(ExportResultCallback cb);
    using ExportPreflightCallback = std::function<RenderPreflightResult(
        const std::shared_ptr<const ExportRenderSnapshot>& snapshot)>;
    void setExportPreflightCallback(ExportPreflightCallback cb);

    /// Production ownership boundary. A fresh session is created for each
    /// queue run and retained until the worker is fully idle. Legacy callback
    /// setters remain available for tests and nonstandard embedders.
    using ExportRenderSessionFactory =
        std::function<std::shared_ptr<ExportRenderSession>()>;
    void setExportRenderSessionFactory(ExportRenderSessionFactory factory);

    /// Supplies the UI's latest render snapshot when a job is queued, so the
    /// job shares it instead of copying the project (RenderQueue::addJob).
    /// Unset (tests) = the project is captured by a save/load round-trip.
    using RenderSnapshotProvider =
        std::function<std::shared_ptr<const RenderSnapshot>()>;
    void setRenderSnapshotProvider(RenderSnapshotProvider provider)
    {
        m_renderSnapshotProvider = std::move(provider);
    }

    /// Optional: receives each finished full-res export frame for segment-cache
    /// write-through (§4.6).  Wired through to RenderQueue::setFrameStoreCallback.
    void setFrameStoreCallback(FrameStoreFn cb) {
        m_frameStoreCallback = [cb = std::move(cb)](
            const std::shared_ptr<const ExportRenderSnapshot>&,
            int64_t tick, const std::shared_ptr<CachedFrame>& frame) {
                if (cb) cb(tick, frame);
            };
    }
    void setSnapshotFrameStoreCallback(SnapshotFrameStoreFn cb) {
        m_frameStoreCallback = std::move(cb);
    }

    /// Update the preview thumbnail (called when panel becomes visible).
    void refreshPreview();

    /// Wait for the picture the preview is rendering, if any, and forget it.
    /// For before the media it may be reading is closed.
    void stopPreview();

private:
    /// Snapshot current in/out points + range-combo selection, apply new
    /// values, refresh the preview, and push a LambdaCommand so Ctrl+Z
    /// reverses the edit.  No-op if the new state equals the current state.
    void applyInOutPointEdit(const std::string& description,
                             int64_t newInPoint,
                             int64_t newOutPoint,
                             int     newRangeComboIdx);

public:

    /// Set the global playback controller (for audio + AV-sync during preview play).
    void setPlaybackController(PlaybackController* controller);

    /// Set the audio engine (for scrub audio and playback).
    void setAudioEngine(AudioEngine* engine);

    /// Set the command stack for undo/redo integration (in/out point edits).
    void setCommandStack(CommandStack* stack) { m_commandStack = stack; }

    // ── Accessors (for testing) ─────────────────────────────────────────

    [[nodiscard]] QComboBox*   presetCombo()    const { return m_presetCombo; }
    [[nodiscard]] QSpinBox*    widthSpin()      const { return m_widthSpin; }
    [[nodiscard]] QSpinBox*    heightSpin()     const { return m_heightSpin; }
    [[nodiscard]] QComboBox*   fpsCombo()       const { return m_fpsCombo; }

    /// True when the user requested an alpha export AND the current target
    /// supports it (the checkbox is only enabled for alpha-capable targets).
    [[nodiscard]] bool exportAlphaRequested() const;
    [[nodiscard]] QLineEdit*   outputPath()     const { return m_outputPath; }
    [[nodiscard]] QPushButton* startButton()    const { return m_startButton; }
    [[nodiscard]] QPushButton* cancelButton()   const { return m_cancelButton; }
    [[nodiscard]] QProgressBar* progressBar()   const { return m_progressBar; }
    [[nodiscard]] QLabel*      statusLabel()    const { return m_statusLabel; }
    [[nodiscard]] QListWidget* jobList()        const { return m_jobList; }
    [[nodiscard]] QSplitter*   queueSplitter()  const { return m_queueSplitter; }

signals:
    /// Emitted when an export job starts.
    void exportStarted(uint32_t jobId);

    /// Emitted with progress updates.
    void exportProgress(uint32_t jobId, float percent);

    /// Emitted when a job completes or fails.
    void exportFinished(uint32_t jobId, bool success, const QString& message);

    /// Emitted when the in-panel preview play/pause state changes.
    /// MainWindow uses this to suspend the Program Monitor's playback
    /// pipeline so it doesn't double-composite while the Export panel
    /// plays its own preview.
    void previewPlaybackToggled(bool playing);

private slots:
    void onPresetChanged(int index);
    void onCodecChanged(int index);
    /// VIDEO/AUDIO section enable switches. Turning VIDEO off makes the export
    /// audio-only; the two can't both be off.
    void onVideoEnabledChanged(bool on);
    void onAudioEnabledChanged(bool on);
    /// Audio-only file format (AAC/MP3/WAV/FLAC) changed in the AUDIO section.
    void onAudioFormatChanged(int index);
    void onCrfChanged(int value);
    void onBrowseOutput();
    void onStartExport();
    /// Start rendering the jobs already sitting in the queue (no new job).
    void onStartQueue();
    void onCancelExport();
    void onPollProgress();
    void onRangeChanged(int index);
    void onPlayPause();
    void onStepForward();
    void onStepBack();
    void onSkipToStart();
    void onSkipToEnd();
    void onPlaybackTick();
    void onAddToQueue();
    void onSetInPoint();
    void onSetOutPoint();
    void onClearInOut();
    void updateFileEstimate();

    // TimelineObserver
    void onInOutChanged() override;
    void onTimelineDestroyed(Timeline* tl) override;

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    std::atomic<bool> m_destroying{false};

    void setupUI();

    /// Persist the directory of `outputPath` as the last-used export
    /// location so future exports default there.
    void rememberExportDir(const std::string& outputPath);

    /// Check for offline media in the timeline. Returns false if the user
    /// decides to cancel the export when warned about offline clips.
    bool checkOfflineMedia(const Timeline* timeline);
    void populatePresets();
    /// Populate the AUDIO section's file-format combo (AAC / MP3 / WAV / FLAC).
    /// Each item carries its AudioCodec int as data.
    void populateAudioFormats();
    void populateCodecs();
    void populateContainers();
    void populateAccel();
    /// Replace the output path's extension with `dotExt` (e.g. ".mp3") so the
    /// filename tracks the chosen export format.  No-op if the field is empty.
    void applyOutputExtension(const QString& dotExt);

    /// True when the VIDEO / AUDIO section enable switches are on. Audio-only
    /// export = video off + audio on.
    [[nodiscard]] bool videoEnabled() const;
    [[nodiscard]] bool audioEnabled() const;

    /// Refresh the AUDIO section's enable/visibility state: the Audio Format
    /// combo is only editable for audio-only exports (muxed audio is AAC), and
    /// the bitrate row only shows for lossy audio-only formats (MP3/AAC).
    void updateAudioSectionState();

    /// Format-combo data encoding: video codecs store their EncoderCodec value
    /// (0..Count-1); audio-only formats (MP3/WAV/AAC/FLAC) store
    /// kAudioFormatBase + AudioCodec, so the single Format dropdown offers both
    /// (Premiere-style — picking an audio format hides the VIDEO section).
    static constexpr int kAudioFormatBase = static_cast<int>(EncoderCodec::Count);
    [[nodiscard]] static bool isAudioFormatData(int data) { return data >= kAudioFormatBase; }

    /// Keep m_outputPath (authoritative full path) and the File Name / Location
    /// header fields in sync with each other.
    void syncOutputPathFromParts();
    void syncPartsFromOutputPath();
    void notifyExportProblem(const QString& message) const;
    /// Enable the "Export with alpha" checkbox only for alpha-capable targets
    /// (ProRes 4444 / 4444 XQ, or Image Sequence/PNG); uncheck it otherwise.
    void updateAlphaAvailability();
    void updateUIFromPreset(ExportPreset preset);
    void onSavePreset();
    void onDeletePreset();
    void loadCustomPresets();
    void initializeSavedSettings();
    QString customPresetsDir() const;
    void syncMatchSequenceSettings();
    /// Select exactly this rate; one the list doesn't offer is added to it.
    void selectFrameRate(double fps);
    void schedulePreviewRefresh();
    /// Stop playing and give the shared transport back to the main timeline.
    void stopPlayback();
    /// Where playback is now, in ticks: with the sound.
    [[nodiscard]] int64_t playbackPosition() const;
    /// Render the picture at `tick` in the background and show it when it is
    /// ready. `reportEmpty`: say so when there is none.
    void renderPreviewFrame(int64_t tick, bool reportEmpty = false);

    /// Show what `render` returns, scaled down to the preview. Both happen on
    /// the preview's thread.
    void requestPreview(std::function<std::shared_ptr<const CachedFrame>()> render,
                        bool reportEmpty = false);

    // ── Queue run helpers ────────────────────────────────────────────────
    /// Wire the render-queue callbacks, reset the composite pipeline, start
    /// the worker, and flip the UI into its running state. Shared by
    /// onStartExport (after addJob) and onStartQueue.
    void armQueueAndRun(uint32_t onlyJobId = 0);
    [[nodiscard]] bool prepareExportRenderSession();
    [[nodiscard]] bool confirmExportOverwrite(const ExportJobConfig* additional = nullptr);
    /// Toggle the run row / cancel button / action buttons / render pip
    /// between running and idle.
    void setRunningUiState(bool running);
    /// "Start Queue" is enabled only when queued jobs exist and no run is
    /// active.
    void updateStartQueueEnabled();

    /// Visual state of one queue row (status pill).
    enum class JobRowState { Queued, Running, Done, Cancelled, Failed, Cancelling };
    /// Find-or-create the row widget for `jobId` and render its status pill,
    /// elided name, Reveal button (Done only) and detail text. `pct` is only
    /// used for Running. Centralizes what used to be scattered setText calls.
    void setJobRowState(uint32_t jobId, JobRowState st, int pct = -1,
                        const QString& detail = QString());

    // ── Widgets ─────────────────────────────────────────────────────────

    // Header (Premiere-style): File Name, Location, Preset, Format.
    QLineEdit*    m_fileNameEdit{nullptr};   // basename view onto m_outputPath
    QLabel*       m_locationLabel{nullptr};  // folder view (clickable link)
    QComboBox*    m_presetCombo{nullptr};
    QToolButton*  m_presetMenuBtn{nullptr};  // "⋯" → Save / Delete preset
    QAction*      m_deletePresetAction{nullptr};
    QCheckBox*    m_matchSequenceCheck{nullptr};

    // Video — lives in m_videoSection; the section's toggle = "include video".
    CollapsibleSection* m_videoSection{nullptr};
    QSpinBox*     m_widthSpin{nullptr};
    QSpinBox*     m_heightSpin{nullptr};
    QComboBox*    m_fpsCombo{nullptr};
    QComboBox*    m_codecCombo{nullptr};
    QComboBox*    m_profileCombo{nullptr};   // ProRes / DNxHR quality profile
    QLabel*       m_profileLabel{nullptr};   // row label (hidden for codecs without a profile)
    QComboBox*    m_accelCombo{nullptr};
    QSlider*      m_crfSlider{nullptr};
    QLabel*       m_crfLabel{nullptr};
    QComboBox*    m_containerCombo{nullptr};
    QCheckBox*    m_alphaCheck{nullptr};   // "Export with alpha" (ProRes 4444 / PNG)

    // Audio — lives in m_audioSection; the section's toggle = "include audio".
    CollapsibleSection* m_audioSection{nullptr};
    QComboBox*    m_audioFormatCombo{nullptr};    // audio-only file format (AAC/MP3/WAV/FLAC)
    QLabel*       m_audioFormatLabel{nullptr};
    QLabel*       m_audioBitrateLabel{nullptr};   // shown for lossy formats (MP3/AAC)
    QComboBox*    m_audioBitrateCombo{nullptr};

    // Range — the hidden combo stays the authoritative state (workspace
    // persistence and every consumer read it); the transport checkbox is a
    // synced view onto it (mockup 04: the RANGE section didn't earn a
    // collapsible).
    QComboBox*    m_rangeCombo{nullptr};
    QCheckBox*    m_rangeCheck{nullptr};
    int64_t m_rangeIn{-2};
    int64_t m_rangeOut{-2};

    // Preview
    QLabel*       m_previewImageLabel{nullptr};
    QLabel*       m_previewInfoLabel{nullptr};
    ExportMiniTimeline* m_miniTimeline{nullptr};
    PreviewCallback m_previewCallback;
    ExportPreflightCallback m_exportPreflightCallback;
    ExportResultCallback m_exportFrameCallback;
    SnapshotFrameStoreFn m_frameStoreCallback;
    ExportRenderSessionFactory m_exportRenderSessionFactory;
    RenderSnapshotProvider m_renderSnapshotProvider;
    std::shared_ptr<ExportRenderSession> m_exportRenderSession;
    ExportRenderExecutor* m_renderExecutor{nullptr};

    // Transport controls
    QPushButton*  m_skipToStartBtn{nullptr};
    QPushButton*  m_stepBackBtn{nullptr};
    QPushButton*  m_playPauseBtn{nullptr};
    QPushButton*  m_stepForwardBtn{nullptr};
    QPushButton*  m_skipToEndBtn{nullptr};
    QPushButton*  m_inPointBtn{nullptr};
    QPushButton*  m_outPointBtn{nullptr};
    QPushButton*  m_clearInOutBtn{nullptr};
    QTimer*       m_playbackTimer{nullptr};
    bool          m_playing{false};
    int64_t       m_playbackStart{0};          ///< where playback began (ticks)
    QElapsedTimer m_playbackTime;              ///< since then

    // The shared transport as the main timeline had it, put back when the
    // preview stops.
    int64_t       m_savedMainPlayhead{-1};
    double        m_savedMainFrameRate{0.0};
    bool          m_savedMainLoop{false};

    // Output
    QLineEdit*    m_outputPath{nullptr};
    QPushButton*  m_browseButton{nullptr};

    // Actions
    QPushButton*  m_startButton{nullptr};
    QPushButton*  m_cancelButton{nullptr};
    QPushButton*  m_addQueueButton{nullptr};
    QPushButton*  m_startQueueButton{nullptr};  // renders already-queued jobs

    // Estimate
    QLabel*       m_estimateLabel{nullptr};

    // Progress — bar/status/cancel live in the run row, shown only while a
    // run is active (mockup 04's dedicated run row).
    QWidget*      m_runRow{nullptr};
    QProgressBar* m_progressBar{nullptr};
    QLabel*       m_statusLabel{nullptr};
    QLabel*       m_renderPip{nullptr};  // "RENDERING FRAME n / m" over the preview
    QSplitter*    m_queueSplitter{nullptr};
    QListWidget*  m_jobList{nullptr};

    // Poll timer for progress
    QTimer*       m_pollTimer{nullptr};

    // Backend
    Project*      m_project{nullptr};
    Timeline*     m_timeline{nullptr};
    PlaybackController* m_playbackController{nullptr};
    AudioEngine*  m_audioEngine{nullptr};
    CommandStack* m_commandStack{nullptr};
    std::unique_ptr<RenderQueue> m_renderQueue;
    uint32_t      m_activeJobId{0};

    /// Guards against recursive re-entry into refreshPreview() which can
    /// cause infinite paint recursion and stack overflow (crash pattern
    /// seen with QDialog::exec during paint events).
    bool m_refreshing{false};
    bool m_refreshPending{false};

    PictureThread m_previewPictures{"Export preview"};   ///< last: joined first
};

} // namespace rt
