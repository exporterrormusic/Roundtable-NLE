#include "panels/audio/TimingWarning.h"
// ExportPanelTransport.cpp
// Preview transport: play/step/skip, in-out points, queue, file estimate.
// Extracted from ExportPanel.cpp for file size (behavior-preserving).

#include "panels/export/ExportPanel.h"
#include "panels/export/ExportMiniTimeline.h"
#include "PathUtils.h"

#include "Theme.h"

#include "command/CommandStack.h"
#include "command/LambdaCommand.h"
#include "Encoder.h"
#include "Muxer.h"
#include "RenderQueue.h"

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
#include "playback/AVSyncClock.h"
#include "playback/PlaybackController.h"
#include "project/Project.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"

#include "MainWindow.h"
#include "App.h"
#include "HardwareDiagnostics.h"
#include "FrameTime.h"

#include <spdlog/spdlog.h>

#include <QMetaObject>


namespace rt {

namespace {

/// Frame grid of the export preview: the chosen output rate, else 30.
/// The combo holds the exact rate (29.97); toInt() made it 29.
RationalFrameRate exportPreviewFrameGrid(const QComboBox* fpsCombo)
{
    const double fps = fpsCombo ? fpsCombo->currentData().toDouble() : 0.0;
    return canonicalFrameRate(fps > 0.0 ? fps : 30.0);
}

/// The frame scaled down to fit into `size`; null if there is none.
QImage exportPreviewPicture(const CachedFrame* frame, const QSize& size)
{
    if (!frame || !frame->width || !frame->height) return {};
    const uint32_t stride = frame->stride ? frame->stride : frame->width * 4;
    if (stride < static_cast<uint64_t>(frame->width) * 4 ||
        frame->pixels.size() < static_cast<size_t>(stride) * frame->height) return {};
    const QImage full(frame->pixels.data(), static_cast<int>(frame->width),
                      static_cast<int>(frame->height), static_cast<int>(stride),
                      QImage::Format_ARGB32);
    const QImage picture = full.scaled(size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    // One that needed no scaling still points into the frame.
    return picture.constBits() == full.constBits() ? full.copy() : picture;
}

} // namespace

void ExportPanel::onRangeChanged(int /*index*/)
{
    updateFileEstimate();
    schedulePreviewRefresh();
}

void ExportPanel::onInOutChanged()
{
    // Lightweight sync: update mini timeline markers and range combo
    // whenever in/out points change from any panel (main timeline, etc.)
    // without re-rendering the full preview (that's expensive).
    if (!m_miniTimeline || !m_timeline) return;

    bool hasEitherInOut = (m_timeline->inPoint() >= 0 ||
                           m_timeline->outPoint() > 0);

    // Only a change to the marks (or a new timeline) restores automatic
    // selection. An ordinary repaint must respect a manually unchecked box.
    if (m_rangeIn != m_timeline->inPoint() || m_rangeOut != m_timeline->outPoint()) {
        m_rangeIn = m_timeline->inPoint();
        m_rangeOut = m_timeline->outPoint();
        if (m_rangeCombo) m_rangeCombo->setCurrentIndex(hasEitherInOut ? 1 : 0);
        updateFileEstimate();
    }

    // Update mini timeline markers
    if (hasEitherInOut) {
        m_miniTimeline->setInOutRange(m_timeline->inPoint(),
                                       m_timeline->outPoint());
    } else {
        m_miniTimeline->setInOutRange(-1, -1);
    }
}

// ── Transport control slots ─────────────────────────────────────────────────

void ExportPanel::renderPreviewFrame(int64_t tick, bool reportEmpty)
{
    if (!m_previewCallback || !m_previewImageLabel || !isVisible() ||
        QApplication::activeModalWidget() || m_destroying.load(std::memory_order_acquire))
        return;
    QSize output(m_widthSpin ? m_widthSpin->value() : 1920,
                 m_heightSpin ? m_heightSpin->value() : 1080);
    if (m_playing) {
        // Limit readback while following the clock. Use whole reductions to
        // keep the aspect ratio exact and avoid reallocating on small resizes.
        const QSize pane = m_previewImageLabel->size() * m_previewImageLabel->devicePixelRatioF();
        const QSize visible = output.scaled(pane, Qt::KeepAspectRatio);
        if (!visible.isEmpty()) {
            while (output.width() % 2 == 0 && output.height() % 2 == 0 &&
                   output.width() / 2 >= visible.width() &&
                   output.height() / 2 >= visible.height())
                output /= 2;
        }
    }
    const auto width = static_cast<uint32_t>(output.width());
    const auto height = static_cast<uint32_t>(output.height());
    // The render reads the published edits, and only this thread publishes.
    if (m_renderSnapshotProvider) (void)m_renderSnapshotProvider();
    requestPreview([render = m_previewCallback, tick, width, height]()
                       -> std::shared_ptr<const CachedFrame> {
        // scrub=true: the exact picture, without the compositor's settle hold.
        auto frame = render(tick, width, height, /*scrub=*/true);
        if (frame) frame->ensurePixels();
        return frame;
    }, reportEmpty);
}

void ExportPanel::requestPreview(
    std::function<std::shared_ptr<const CachedFrame>()> render, bool reportEmpty)
{
    m_previewPictures.request([this, render = std::move(render), reportEmpty,
                               size = m_previewImageLabel->size()]() -> PictureThread::Show {
        return [this, reportEmpty, picture = exportPreviewPicture(render().get(), size)] {
            if (!picture.isNull())
                m_previewImageLabel->setPixmap(QPixmap::fromImage(picture));
            else if (reportEmpty && !QApplication::activeModalWidget())   // renders pause for those
                m_previewImageLabel->setText(tr("No clips at playhead"));
        };
    });
}

void ExportPanel::stopPreview()
{
    m_previewPictures.stop();
}

void ExportPanel::stopPlayback()
{
    m_playing = false;
    m_playbackTimer->stop();
    m_playPauseBtn->setText(QStringLiteral("\u25B6")); // ▶

    if (m_playbackController) {
        m_playbackController->pause();
        m_playbackController->setLoopEnabled(m_savedMainLoop);
        if (m_savedMainFrameRate > 0.0) {
            m_playbackController->setFrameRate(m_savedMainFrameRate);
            m_savedMainFrameRate = 0.0;
        }
        if (m_savedMainPlayhead >= 0) {
            m_playbackController->seekTo(m_savedMainPlayhead);
            m_savedMainPlayhead = -1;
        }
    }

    // Wake the Program Monitor's pipeline back up — it suspended
    // itself on Play to avoid double-composite contention.
    emit previewPlaybackToggled(false);
}

void ExportPanel::onPlayPause()
{
    if (!m_miniTimeline || (!m_timeline && !m_playing)) return;

    if (m_playing) {
        stopPlayback();
        // Render one high-quality frame at current position
        if (m_timeline) renderPreviewFrame(m_miniTimeline->playhead());
    } else {
        // -- Play ---------------------------------------------------------
        m_playing = true;
        m_playPauseBtn->setText(QStringLiteral("\u23F8")); // ⏸

        // Save the main timeline's current playhead so we can restore it
        // when export playback stops.
        if (m_playbackController)
            m_savedMainPlayhead = m_playbackController->pollPosition();

        // Suspend the Program Monitor's playback pipeline BEFORE we
        // call m_playbackController->play().  The shared controller
        // drives the main FrameClock too; without suspension the
        // FrameProducer thread would race this preview's renders
        // on m_compositeMutex, doubling effective work and
        // producing the choppy-video / smooth-audio symptom users see
        // on 60 fps ProRes preview playback.
        emit previewPlaybackToggled(true);

        const RationalFrameRate grid = exportPreviewFrameGrid(m_fpsCombo);
        const double fps = static_cast<double>(grid.numerator) / grid.denominator;

        // The first frame, without waiting for the timer.
        m_playbackStart = m_miniTimeline->playhead();
        renderPreviewFrame(m_playbackStart);

        // Seek PlaybackController to mini-timeline position and play (audio)
        if (m_playbackController) {
            // The controller is shared with the main timeline: remember its
            // settings so stopping the preview puts them back.
            m_savedMainFrameRate = m_playbackController->frameRate();
            m_savedMainLoop = m_playbackController->isLoopEnabled();
            m_playbackController->setFrameRate(fps);
            m_playbackController->setLoopEnabled(false);
            m_playbackController->seekTo(m_playbackStart);
            m_playbackController->play();
        }
        m_playbackTime.start();

        // Looks twice per frame which one is due; that costs next to nothing.
        m_playbackTimer->start(std::max(static_cast<int>(500.0 / fps), 4));
    }
}

int64_t ExportPanel::playbackPosition() const
{
    // Stopped by itself: at the end of the sequence.
    if (m_playbackController && !m_playbackController->isPlaying())
        return m_playbackController->currentTick();
    // The sound's own clock keeps the picture with the sound. Without a sound
    // device it stands still, and the time that has passed has to do.
    const auto* sound = m_playbackController ? m_playbackController->syncClock() : nullptr;
    if (sound && sound->isRunning()) return sound->currentTick();
    return m_playbackStart + m_playbackTime.nsecsElapsed() * 48 / 1'000'000;
}

void ExportPanel::onPlaybackTick()
{
    if (!m_miniTimeline || !m_timeline) {
        onPlayPause(); // Stop
        return;
    }

    // Determine the end-of-range
    int64_t endTick = m_timeline->duration();
    if (m_rangeCombo && m_rangeCombo->currentIndex() == 1) {
        int64_t outPt = m_timeline->outPoint();
        if (outPt > 0) endTick = outPt;
    }

    // The transport stops by itself at the end of the sequence, parked on the
    // start of a frame: that can be a little before the end.
    const RationalFrameRate grid = exportPreviewFrameGrid(m_fpsCombo);
    const bool stopped = m_playbackController && !m_playbackController->isPlaying();
    const int64_t position = playbackPosition();
    if (position >= endTick || (stopped && stepFrames(position, 1, grid) >= endTick)) {
        // Reached the end — stop playback
        m_miniTimeline->setPlayhead(endTick);
        // Pausing below renders the final frame once.
        onPlayPause();
        return;
    }
    if (stopped) {
        onPlayPause();
        return;
    }

    const int64_t tick = std::max(frameStartAtOrBefore(position, grid), m_playbackStart);
    if (tick == m_miniTimeline->playhead()) return;   // still the same frame
    m_miniTimeline->setPlayhead(tick);

    // When a picture takes longer than a frame,
    // the frames it missed are skipped, so the picture stays with the audio.
    static int s_tickCount = 0;
    if (++s_tickCount <= 5 || s_tickCount % 30 == 0) {
        spdlog::info("[EXPORT-PLAYBACK] tick={} endTick={} fps={}/{}",
                     tick, endTick, grid.numerator, grid.denominator);
    }
    renderPreviewFrame(tick);
}

void ExportPanel::onStepForward()
{
    if (!m_miniTimeline || !m_timeline) return;

    // Stop playback if playing
    if (m_playing) onPlayPause();

    int64_t next = stepFrames(m_miniTimeline->playhead(), 1,
                              exportPreviewFrameGrid(m_fpsCombo));
    int64_t maxTick = m_timeline->duration();
    if (next > maxTick) next = maxTick;

    m_miniTimeline->setPlayhead(next);
    renderPreviewFrame(next);
}

void ExportPanel::onStepBack()
{
    if (!m_miniTimeline || !m_timeline) return;

    if (m_playing) onPlayPause();

    const int64_t prev = stepFrames(m_miniTimeline->playhead(), -1,
                                    exportPreviewFrameGrid(m_fpsCombo));

    m_miniTimeline->setPlayhead(prev);
    renderPreviewFrame(prev);
}

void ExportPanel::onSkipToStart()
{
    if (!m_miniTimeline || !m_timeline) return;

    if (m_playing) onPlayPause();

    int64_t startTick = 0;
    if (m_rangeCombo && m_rangeCombo->currentIndex() == 1) {
        int64_t inPt = m_timeline->inPoint();
        if (inPt >= 0) startTick = inPt;
    }

    m_miniTimeline->setPlayhead(startTick);
    renderPreviewFrame(startTick);
}

void ExportPanel::onSkipToEnd()
{
    if (!m_miniTimeline || !m_timeline) return;

    if (m_playing) onPlayPause();

    int64_t endTick = m_timeline->duration();
    if (m_rangeCombo && m_rangeCombo->currentIndex() == 1) {
        int64_t outPt = m_timeline->outPoint();
        if (outPt > 0) endTick = outPt;
    }

    m_miniTimeline->setPlayhead(endTick);
    renderPreviewFrame(endTick);
}

// ── File size estimation ────────────────────────────────────────────────────

void ExportPanel::updateFileEstimate()
{
    if (!m_estimateLabel || !m_timeline) return;

    // Calculate duration in seconds
    double durSec = 0.0;
    if (m_rangeCombo && m_rangeCombo->currentIndex() == 1) {
        int64_t inPt  = m_timeline->inPoint();
        int64_t outPt = m_timeline->outPoint();
        const auto grid = exportPreviewFrameGrid(m_fpsCombo);
        const int64_t start = inPt < 0 ? 0 : frameIndexToTick(firstFrameAtOrAfter(inPt, grid), grid);
        const int64_t end = outPt > 0 && outPt > inPt ? outPt : m_timeline->duration();
        durSec = ticksToSeconds(end - start);
    } else {
        durSec = ticksToSeconds(m_timeline->duration());
    }

    if (durSec <= 0) {
        m_estimateLabel->setText(QString());
        return;
    }

    auto humanSize = [](double bytes) -> QString {
        if (bytes >= 1024.0 * 1024.0 * 1024.0)
            return QString::number(bytes / (1024.0 * 1024.0 * 1024.0), 'f', 2) + " GB";
        if (bytes >= 1024.0 * 1024.0)
            return QString::number(bytes / (1024.0 * 1024.0), 'f', 1) + " MB";
        return QString::number(bytes / 1024.0, 'f', 0) + " KB";
    };

    // Audio-only export (VIDEO switch off): estimate from the audio config,
    // not a video bitrate.
    if (!videoEnabled()) {
        AudioMixdownConfig ac;
        ac.codec = m_audioFormatCombo
            ? static_cast<AudioCodec>(m_audioFormatCombo->currentData().toInt())
            : AudioCodec::AAC;
        ac.sampleRate = 48000;
        ac.channels = 2;
        if (m_audioBitrateCombo && m_audioBitrateCombo->currentData().isValid())
            ac.bitrate = m_audioBitrateCombo->currentData().toInt();
        const double sizeBytes = static_cast<double>(
            AudioMixdown::estimateFileSize(ac, durSec));
        m_estimateLabel->setText(tr("Est. %1 — %2s (audio only)")
            .arg(humanSize(sizeBytes))
            .arg(QString::number(durSec, 'f', 1)));
        return;
    }

    int w = m_widthSpin->value();
    int h = m_heightSpin->value();
    double fps = m_fpsCombo->currentData().toDouble();
    if (fps <= 0.0) fps = 30.0;
    auto codec = static_cast<EncoderCodec>(m_codecCombo->currentData().toInt());

    // Estimate bitrate in kbps based on codec + quality + resolution
    double pixelsPerFrame = static_cast<double>(w) * h;
    double qualityFactor = 0.5 + (m_crfSlider->value() / 100.0) * 1.5; // 0.5..2.0

    double bitrateKbps = 0;
    switch (codec) {
    case EncoderCodec::H264:
        // H.264: ~5-15 Mbps for 1080p at high quality
        bitrateKbps = (pixelsPerFrame / (1920.0 * 1080.0)) * 8000 * qualityFactor;
        break;
    case EncoderCodec::H265:
        // H.265 is ~40% more efficient than H.264
        bitrateKbps = (pixelsPerFrame / (1920.0 * 1080.0)) * 5000 * qualityFactor;
        break;
    case EncoderCodec::AV1:
        // AV1 is ~30% more efficient than H.265
        bitrateKbps = (pixelsPerFrame / (1920.0 * 1080.0)) * 3500 * qualityFactor;
        break;
    case EncoderCodec::ProRes:
    case EncoderCodec::DNxHR:
        // ProRes 422 HQ and DNxHR HQ: ~220 Mbps for 1080p30
        bitrateKbps = (pixelsPerFrame / (1920.0 * 1080.0)) * (fps / 30.0) * 220000;
        break;
    case EncoderCodec::ImageSequence:
        // PNG: ~30 MB/frame for 1080p (lossless, varies widely)
        bitrateKbps = (pixelsPerFrame * 4 * 8) / 1000.0 * 0.3; // ~30% of raw
        break;
    default:
        bitrateKbps = 8000 * qualityFactor;
        break;
    }

    // Calculate estimated file size
    double sizeBytes = (bitrateKbps * 1000.0 / 8.0) * durSec;
    // Add ~10% for audio if included
    if (audioEnabled())
        sizeBytes *= 1.10;

    // Format human-readable
    QString sizeStr = humanSize(sizeBytes);

    int64_t totalFrames = static_cast<int64_t>(durSec * fps);
    m_estimateLabel->setText(
        tr("Est. %1 - %2 frames - %3s")
            .arg(sizeStr)
            .arg(totalFrames)
            .arg(QString::number(durSec, 'f', 1)));
}

// ── Add to Queue ────────────────────────────────────────────────────────────

void ExportPanel::onSetInPoint()
{
    if (m_timeline && m_miniTimeline) {
        const int64_t playhead = m_miniTimeline->playhead();
        applyInOutPointEdit("Set in point",
                            playhead, m_timeline->outPoint(), 1);
        spdlog::info("ExportPanel: In point set at tick={} (button)", playhead);
    }
}

void ExportPanel::onSetOutPoint()
{
    if (m_timeline && m_miniTimeline) {
        const int64_t playhead = m_miniTimeline->playhead();
        applyInOutPointEdit("Set out point",
                            m_timeline->inPoint(), playhead, 1);
        spdlog::info("ExportPanel: Out point set at tick={} (button)", playhead);
    }
}

void ExportPanel::onClearInOut()
{
    if (m_timeline) {
        applyInOutPointEdit("Clear in/out points", -1, -1, 0);
        spdlog::info("ExportPanel: In/Out points cleared (button)");
    }
}

void ExportPanel::onAddToQueue()
{
    if (m_outputPath->text().isEmpty()) {
        notifyExportProblem(tr("Select an output file before adding the export to the queue."));
        return;
    }

    if (!m_project || !m_timeline) {
        notifyExportProblem(tr("Open a project sequence before adding an export to the queue."));
        return;
    }

    auto config = buildJobConfig();
    if(!studio2::confirmTimingReads(this,*m_timeline,config)) return;
    if (!config.audioOnly) {
        if (!m_exportRenderSessionFactory && !m_exportFrameCallback) {
            notifyExportProblem(tr("The video renderer is unavailable. Reopen the project and try again."));
            return;
        }
        if (!checkOfflineMedia(m_timeline))
            return;
    }
    rememberExportDir(pathToUtf8(config.outputPath));
    // One full queue-time snapshot drives both video and audio even if the
    // user edits this sequence or opens another project before Start Queue.
    uint32_t jobId = m_renderQueue->addJob(
        config, m_project, m_timeline,
        m_renderSnapshotProvider ? m_renderSnapshotProvider() : nullptr);

    // Show job in list; "Start Queue" arms now that a job is pending.
    setJobRowState(jobId, JobRowState::Queued);
    updateStartQueueEnabled();

    m_statusLabel->setText(tr("Job %1 added to queue").arg(jobId));
    spdlog::info("ExportPanel: added job {} to queue: {}", jobId, pathToUtf8(config.outputPath));
}
} // namespace rt
