/*
 * ExportPanel.cpp — Export settings and render queue UI implementation.
 */

#include "panels/export/ExportPanel.h"
#include "ExportFileName.h"
#include "panels/export/ExportMiniTimeline.h"
#include "PathUtils.h"
#include "FrameTime.h"

#include "Theme.h"
#include "NotificationCenter.h"

#include "command/CommandStack.h"
#include "command/LambdaCommand.h"
#include "Encoder.h"
#include "Muxer.h"
#include "RenderQueue.h"
#include "panels/export/ExportRenderExecutor.h"
#include "panels/export/ExportRenderSession.h"

#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QApplication>
#include <QMenu>
#include <QMessageBox>
#include <QSettings>
#include <QShowEvent>
#include <QSplitter>

#include "audio/AudioEngine.h"
#include "cache/FrameCache.h"
#include "playback/PlaybackController.h"
#include "project/Project.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"

#include "MainWindow.h"
#include "App.h"
#include "HardwareDiagnostics.h"

#include <spdlog/spdlog.h>

#include <QMetaObject>

namespace rt {

ExportPanel::ExportPanel(QWidget* parent)
    : QWidget(parent)
    , m_renderQueue(std::make_unique<RenderQueue>())
{
    m_renderExecutor = new ExportRenderExecutor(this);
    setupUI();
    initializeSavedSettings();
    setFocusPolicy(Qt::StrongFocus);

    m_pollTimer = new QTimer(this);
    m_pollTimer->setInterval(100); // 10 Hz progress updates
    connect(m_pollTimer, &QTimer::timeout, this, &ExportPanel::onPollProgress);
}

bool ExportPanel::isExporting() const noexcept
{
    return m_renderQueue && m_renderQueue->isRunning();
}

void ExportPanel::notifyExportProblem(const QString& message) const
{
    if (auto* center = NotificationCenter::current()) {
        center->postWarning(tr("Export unavailable"), message);
        return;
    }
    QMessageBox::warning(const_cast<ExportPanel*>(this), tr("Export"), message);
}

ExportPanel::~ExportPanel()
{
    shutdownExportRendering();

    // Unregister from timeline observer
    if (m_timeline)
        m_timeline->removeObserver(this);
}

void ExportPanel::shutdownExportRendering()
{
    m_destroying.store(true, std::memory_order_release);
    if (m_renderExecutor) m_renderExecutor->requestStop();
    if (m_pollTimer) m_pollTimer->stop();
    if (m_playbackTimer) m_playbackTimer->stop();
    stopPreview();

    // Stop the render queue and join the worker thread so the process
    // can release the session before shared media/GPU dependencies disappear.
    if (m_renderQueue) {
        m_renderQueue->cancelAll();
        m_renderQueue->waitForAll();
        m_renderQueue->setProgressCallback({});
        m_renderQueue->setCompleteCallback({});
        m_renderQueue->setSnapshotResourcePreflightCallback({});
        m_renderQueue->setSnapshotFrameRenderResultCallback({});
        m_renderQueue->setSnapshotFrameStoreCallback({});
    }

    m_exportFrameCallback = {};
    m_previewCallback = {};
    m_exportPreflightCallback = {};
    m_frameStoreCallback = {};
    m_exportRenderSession.reset();
    if (m_renderExecutor) m_renderExecutor->discardPendingWork();
    m_exportRenderSessionFactory = {};
}

void ExportPanel::onTimelineDestroyed(Timeline* tl)
{
    // The timeline is being freed. Drop our cached pointer so nothing here
    // dereferences it later. Do NOT call removeObserver() — the timeline is
    // mid-destruction and its observer list is going away with it.
    if (tl == m_timeline)
        m_timeline = nullptr;
}

void ExportPanel::setTimeline(Timeline* timeline)
{
    // Unregister from old timeline
    if (m_timeline)
        m_timeline->removeObserver(this);

    if (timeline != m_timeline) m_rangeIn = m_rangeOut = -2;
    m_timeline = timeline;
    if (!timeline) stopPreview();

    // Register as observer on new timeline so in/out point changes from
    // other panels (main timeline, Program Monitor) are reflected here.
    if (m_timeline) {
        m_timeline->addObserver(this);
        onInOutChanged();
    }

    spdlog::info("ExportPanel::setTimeline called, deferring refreshPreview");

    // When the timeline is cleared (project switch / close), reset the
    // output path so the next setTimeline/setProject call will regenerate
    // it from the new sequence name rather than keeping the stale path.
    if (m_outputPath && !timeline) {
        m_outputPath->clear();
        m_outputPath->setPlaceholderText(tr("Select output file..."));
    }

    // Default the output path to the sequence name (only if the field is
    // still empty / showing the placeholder — don't overwrite a user-set path).
    if (m_outputPath && m_outputPath->text().isEmpty() && timeline) {
        QString seqName = QString::fromStdString(timeline->name());
        if (!seqName.isEmpty())
            m_outputPath->setPlaceholderText(
                tr("e.g. %1.mp4").arg(exportFileName(seqName)));
    }

    // Reflect any path change in the File Name / Location header fields.
    syncPartsFromOutputPath();

    // Defer refreshPreview to the next event-loop iteration.
    // Calling compositeFrame synchronously during setCurrentProject can
    // crash because GPU resources (VMA allocator / readback buffer) may
    // not be fully initialised when the timeline is wired to panels.
    schedulePreviewRefresh();
}

void ExportPanel::setPlaybackController(PlaybackController* controller)
{
    m_playbackController = controller;
}

void ExportPanel::setAudioEngine(AudioEngine* engine)
{
    m_audioEngine = engine;
}

void ExportPanel::setProject(Project* project)
{
    m_project = project;

    // Auto-fill a default output path from the sequence name if still empty
    if (m_outputPath && m_outputPath->text().isEmpty() && project && project->timeline()) {
        QString seqName = QString::fromStdString(project->timeline()->name());
        if (!seqName.isEmpty()) {
            seqName = exportFileName(seqName);
            // Prefer the last-used export directory (if it still exists)
            // over the project directory — this is what the user expects
            // and runs before showEvent(), which would otherwise be
            // blocked by the field already holding the project default.
#ifdef ROUNDTABLE_PORTABLE_EDITOR
            QSettings settings(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("RoundtableMedia"),
#else
            QSettings settings(QStringLiteral("RoundtableMedia"),
#endif
                               QStringLiteral("RoundtableNLE"));
            QString lastDir =
                settings.value(QStringLiteral("export/lastOutputDir")).toString();

            if (!lastDir.isEmpty() && QDir(lastDir).exists()) {
                m_outputPath->setText(lastDir + QStringLiteral("/")
                                      + seqName + QStringLiteral(".mp4"));
            } else {
                // Fall back to a path inside the project's directory
                std::filesystem::path projDir = project->filePath().parent_path();
                if (!projDir.empty()) {
                    QString defaultPath = QString::fromStdString(pathToUtf8(
                        projDir / utf8ToPath((seqName + QStringLiteral(".mp4")).toStdString())));
                    m_outputPath->setText(defaultPath);
                } else {
                    // No project path yet — just show a placeholder hint
                    m_outputPath->setPlaceholderText(
                        tr("e.g. %1.mp4").arg(seqName));
                }
            }
        }
    }

    // Sync match-sequence settings now that we have project settings
    if (m_matchSequenceCheck && m_matchSequenceCheck->isChecked())
        syncMatchSequenceSettings();

    // Reflect the (possibly auto-filled) path in the File Name / Location fields.
    syncPartsFromOutputPath();
}

void ExportPanel::syncMatchSequenceSettings()
{
    if (!m_project)
        return;
    auto& settings = m_project->settings();
    m_widthSpin->setValue(static_cast<int>(settings.resolution().width));
    m_heightSpin->setValue(static_cast<int>(settings.resolution().height));
    selectFrameRate(settings.frameRate());
}

void ExportPanel::selectFrameRate(double fps)
{
    // Compared the way they are exported: 59.94 and 60 are different rates.
    const auto wanted = canonicalFrameRate(fps);
    int index = 0;
    for (; index < m_fpsCombo->count(); ++index) {
        const auto rate = canonicalFrameRate(m_fpsCombo->itemData(index).toDouble());
        if (rate.numerator == wanted.numerator && rate.denominator == wanted.denominator) break;
    }
    if (index == m_fpsCombo->count())
        m_fpsCombo->addItem(QString::number(fps, 'g', 6), fps);
    m_fpsCombo->setCurrentIndex(index);
}

void ExportPanel::setPreviewCallback(PreviewCallback cb)
{
    m_previewCallback = std::move(cb);
}

void ExportPanel::setExportFrameCallback(ExportFrameCallback cb)
{
    if (!cb) {
        m_exportFrameCallback = nullptr;
        return;
    }
    m_exportFrameCallback = [cb = std::move(cb)](
        const std::shared_ptr<const ExportRenderSnapshot>& snapshot,
        int64_t tick, uint32_t w, uint32_t h, bool scrub, bool preserveAlpha) {
        RenderResult result;
        result.timelineTick = tick;
        result.frame = cb(snapshot, tick, w, h, scrub, preserveAlpha);
        if (!result.frame)
            result.status = RenderResultStatus::Pending;
        else if (result.frame->width == 0 || result.frame->height == 0)
            result.status = RenderResultStatus::Blank;
        else
            result.status = RenderResultStatus::Ready;
        result.diagnostics.status = result.status;
        return result;
    };
}

void ExportPanel::setExportResultCallback(ExportResultCallback cb)
{
    m_exportFrameCallback = std::move(cb);
}

void ExportPanel::setExportPreflightCallback(ExportPreflightCallback cb)
{
    m_exportPreflightCallback = std::move(cb);
}

void ExportPanel::setExportRenderSessionFactory(
    ExportRenderSessionFactory factory)
{
    m_exportRenderSessionFactory = std::move(factory);
}

void ExportPanel::applyInOutPointEdit(const std::string& description,
                                       int64_t newInPoint,
                                       int64_t newOutPoint,
                                       int     newRangeComboIdx)
{
    if (!m_timeline) return;

    const int64_t oldInPoint  = m_timeline->inPoint();
    const int64_t oldOutPoint = m_timeline->outPoint();
    const int     oldRangeIdx = m_rangeCombo ? m_rangeCombo->currentIndex() : 0;

    if (oldInPoint == newInPoint && oldOutPoint == newOutPoint
        && oldRangeIdx == newRangeComboIdx) {
        return; // no observable change
    }

    auto apply = [this](int64_t in, int64_t out, int rangeIdx) {
        if (m_destroying.load(std::memory_order_acquire)) return;
        if (!m_timeline) return;
        if (in < 0 && out < 0) {
            m_timeline->clearInOutPoints();
        } else {
            // setInPoint/setOutPoint accept -1 as "not set", so this also
            // covers the "only one of them is set" case.
            m_timeline->setInPoint(in);
            m_timeline->setOutPoint(out);
        }
        if (m_rangeCombo)
            m_rangeCombo->setCurrentIndex(rangeIdx);
        refreshPreview();
    };

    apply(newInPoint, newOutPoint, newRangeComboIdx);

    if (m_commandStack) {
        m_commandStack->pushWithoutExecute(std::make_unique<LambdaCommand>(
            description,
            [apply, newInPoint, newOutPoint, newRangeComboIdx]() {
                apply(newInPoint, newOutPoint, newRangeComboIdx);
            },
            [apply, oldInPoint, oldOutPoint, oldRangeIdx]() {
                apply(oldInPoint, oldOutPoint, oldRangeIdx);
            }));
    }
}

void ExportPanel::hideEvent(QHideEvent* event)
{
    // Another page: its transport must not stay with the preview.
    if (m_playing && !event->spontaneous() && !m_destroying.load(std::memory_order_acquire))
        stopPlayback();
    QWidget::hideEvent(event);
}

void ExportPanel::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);

    // Restore the last used output directory, preferring it over the
    // project-directory default so the user's last export location is preserved.
#ifdef ROUNDTABLE_PORTABLE_EDITOR
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("RoundtableMedia"), QStringLiteral("RoundtableNLE"));
#else
    QSettings settings(QStringLiteral("RoundtableMedia"), QStringLiteral("RoundtableNLE"));
#endif
    QString lastDir = settings.value(QStringLiteral("export/lastOutputDir")).toString();
    // Only restore it if the directory still exists on disk (it may have
    // been on a removed drive or deleted since the last session).
    if (!lastDir.isEmpty() && QDir(lastDir).exists() && m_outputPath && m_timeline) {
        QString seqName = QString::fromStdString(m_timeline->name());
        if (!seqName.isEmpty()) {
            QString preferredPath = lastDir + QStringLiteral("/") + exportFileName(seqName) + QStringLiteral(".mp4");
            // Only override if the current path is not a user-set absolute path
            QString cur = m_outputPath->text().trimmed();
            if (cur.isEmpty() || cur == m_outputPath->placeholderText()) {
                m_outputPath->setText(preferredPath);
            }
        }
    }

    // Reflect the resolved path in the File Name / Location header fields.
    syncPartsFromOutputPath();

    // Defer refreshPreview to the next event-loop iteration to avoid
    // triggering GPU composition + widget state changes synchronously
    // during a show event (which can happen during QDialog::exec event loops).
    schedulePreviewRefresh();
    // Grab keyboard focus so Space/Left/Right/I/O work immediately
    // without requiring the user to click in the panel first.
    setFocus(Qt::OtherFocusReason);
}

void ExportPanel::keyPressEvent(QKeyEvent* event)
{
    switch (event->key()) {
    case Qt::Key_Space:
        onPlayPause();
        event->accept();
        return;
    case Qt::Key_Right:
        onStepForward();
        event->accept();
        return;
    case Qt::Key_Left:
        onStepBack();
        event->accept();
        return;
    case Qt::Key_Home:
        onSkipToStart();
        event->accept();
        return;
    case Qt::Key_End:
        onSkipToEnd();
        event->accept();
        return;
    case Qt::Key_Escape: {
        // Navigate back to the timeline page.
        // Find the MainWindow by walking up the widget hierarchy.
        for (QWidget* w = parentWidget(); w; w = w->parentWidget()) {
            if (auto* mw = qobject_cast<MainWindow*>(w)) {
                mw->setCurrentPage(Page::Timeline);
                break;
            }
        }
        event->accept();
        return;
    }
    case Qt::Key_I:
        // Set In point at current playhead position
        if (m_timeline && m_miniTimeline) {
            const int64_t playhead = m_miniTimeline->playhead();
            applyInOutPointEdit("Set in point",
                                playhead, m_timeline->outPoint(), 1);
            spdlog::info("ExportPanel: In point set at tick={}", playhead);
        }
        event->accept();
        return;
    case Qt::Key_O:
        // Set Out point at current playhead position
        if (m_timeline && m_miniTimeline) {
            const int64_t playhead = m_miniTimeline->playhead();
            applyInOutPointEdit("Set out point",
                                m_timeline->inPoint(), playhead, 1);
            spdlog::info("ExportPanel: Out point set at tick={}", playhead);
        }
        event->accept();
        return;
    case Qt::Key_Delete:
    case Qt::Key_Backspace:
        // Clear in/out points
        if (m_timeline) {
            applyInOutPointEdit("Clear in/out points", -1, -1, 0);
            spdlog::info("ExportPanel: In/Out points cleared");
        }
        event->accept();
        return;
    case Qt::Key_X:
        if (event->modifiers() == (Qt::ControlModifier | Qt::ShiftModifier)) {
            // Ctrl+Shift+X — clear in/out points
            if (m_timeline) {
                applyInOutPointEdit("Clear in/out points", -1, -1, 0);
                spdlog::info("ExportPanel: In/Out points cleared via Ctrl+Shift+X");
            }
            event->accept();
            return;
        }
        break;
    default:
        break;
    }
    QWidget::keyPressEvent(event);
}

void ExportPanel::schedulePreviewRefresh()
{
    if (m_refreshPending) return;
    m_refreshPending = true;
    QTimer::singleShot(0, this, [this]() {
        if (m_refreshPending && !m_destroying.load(std::memory_order_acquire))
            refreshPreview();
    });
}

void ExportPanel::refreshPreview()
{
    m_refreshPending = false;
    // Re-entrancy guard: prevent recursive paint cycles when refreshPreview
    // is triggered during paint event processing (e.g. during QDialog::exec).
    if (m_refreshing) {
        spdlog::warn("ExportPanel::refreshPreview: re-entrancy detected, skipping");
        return;
    }
    m_refreshing = true;

    // Skip GPU compositing when a modal dialog is active (QDialog::exec
    // event loop).  The GPU compositing + QPixmap::setPixmap cascade
    // during nested event loops exhausts the C++ heap.  The existing
    // preview remains on screen, which is fine — the user is in a dialog.
    if (QApplication::activeModalWidget() != nullptr) {
        m_refreshing = false;
        return;
    }

    if (!m_previewImageLabel || !m_timeline) { m_refreshing = false; return; }
    spdlog::info("ExportPanel::refreshPreview starting");

    // Update mini timeline with sequence info
    if (m_miniTimeline) {
        m_miniTimeline->setDuration(m_timeline->duration());

        onInOutChanged();
    }

    // Update info label text
    if (m_previewInfoLabel) {
        double durSec = ticksToSeconds(m_timeline->duration());
        int mins = static_cast<int>(durSec) / 60;
        int secs = static_cast<int>(durSec) % 60;
        const auto grid = canonicalFrameRate(m_fpsCombo ? m_fpsCombo->currentData().toDouble() : 30.0);
        const auto fraction = m_timeline->duration() % kTicksPerSecond;
        const int frames = static_cast<int>(tickToFrameIndex(fraction, grid));
        QString infoText = QString("%1x%2  |  %3:%4:%5")
            .arg(m_widthSpin ? m_widthSpin->value() : 1920)
            .arg(m_heightSpin ? m_heightSpin->value() : 1080)
            .arg(mins, 2, 10, QChar('0'))
            .arg(secs, 2, 10, QChar('0'))
            .arg(frames, 2, 10, QChar('0'));

        // Show in/out range info if set
        if (m_rangeCombo && m_rangeCombo->currentIndex() == 1) {
            int64_t inPt = m_timeline->inPoint();
            int64_t outPt = m_timeline->outPoint();
            if (inPt >= 0 && outPt > 0 && outPt > inPt) {
                double rangeSec = ticksToSeconds(outPt - inPt);
                int rm = static_cast<int>(rangeSec) / 60;
                int rs = static_cast<int>(rangeSec) % 60;
                infoText += QString("  (In/Out: %1:%2)").arg(rm, 2, 10, QChar('0')).arg(rs, 2, 10, QChar('0'));
            } else if (inPt >= 0 && outPt <= 0) {
                infoText += "  (In point set, no out point)";
            } else if (outPt > 0 && inPt < 0) {
                infoText += "  (Out point set, no in point)";
            } else {
                infoText += "  (In/out not usable)";
            }
        }
        m_previewInfoLabel->setText(infoText);
    }

    if (!isVisible()) {
        m_refreshing = false;
        return;
    }
    if (!m_previewCallback) {
        m_previewImageLabel->setText("No preview available");
        m_refreshing = false;
        return;
    }

    // Render first frame — preserve the current playhead position instead of
    // always jumping to 0 or to the in-point (fixes bug where setting an out-point
    // with the O key would snap the playhead back to the in-point or beginning).
    int64_t previewTick = m_miniTimeline ? m_miniTimeline->playhead() : 0;

    // If switching to "In to Out" range and the playhead is outside the range,
    // snap to the in-point so the preview shows valid content.
    if (m_rangeCombo && m_rangeCombo->currentIndex() == 1 && m_timeline->inPoint() >= 0) {
        int64_t outPt = m_timeline->outPoint();
        if (previewTick < m_timeline->inPoint() || (outPt > 0 && previewTick > outPt))
            previewTick = m_timeline->inPoint();
    }

    // Set mini timeline playhead to match
    if (m_miniTimeline) {
        m_miniTimeline->setPlayhead(previewTick);
    }

    renderPreviewFrame(previewTick, /*reportEmpty=*/true);

    m_refreshing = false;
}

} // namespace rt
