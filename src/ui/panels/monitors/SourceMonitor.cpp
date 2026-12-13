/*
 * SourceMonitor.cpp -- media loading, in/out marks, display.
 *
 * Constructor/setupUI --> SourceMonitorUI.cpp
 * Drag/drop --> SourceMonitorDrag.cpp ; audio --> SourceMonitorAudio.cpp
 */

#include "panels/monitors/SourceMonitor.h"
#include "panels/monitors/WaveformDisplayWidget.h"
#include "MediaTaskQueue.h"

#include "Theme.h"
#include "cache/FrameCache.h"

#include "viewport/Viewport.h"
#include "widgets/MiniTimeline.h"
#include "widgets/TransportButton.h"
#include "playback/PlaybackController.h"
#include "playback/MediaPool.h"
#include "playback/MediaSourceService.h"
#include "audio/AudioFile.h"
#include "PathUtils.h"
#include "audio/AudioEngine.h"
#include "audio/AudioPlaybackService.h"
#include "playback/AVSyncClock.h"
#include "timeline/Timeline.h"
#include "project/Project.h"
#include <limits>
#include "timeline/Track.h"
#include "timeline/AudioClip.h"
#include "timeline/SequenceClip.h"

#ifdef ROUNDTABLE_HAS_SPINE
#include "CompositeService.h"
#include "timeline/SpineClip.h"
#endif

#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QStackedLayout>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QDrag>
#include <QMimeData>
#include <QAction>
#include <QMouseEvent>
#include <QComboBox>
#include <QMenu>
#include <QSettings>
#include <QPainter>
#include <QPointer>
#include <QResizeEvent>
#include <QTimer>
#include <QTreeWidget>
#include <QApplication>

#include <algorithm>
#include <cmath>
#include <thread>

namespace rt {

namespace {
// Still-image extensions. FFmpeg's image2 demuxer reports a real but tiny
// "duration" for JPGs (e.g. 0.04s @ 25fps), which would otherwise shrink
// the Source Monitor's standalone duration to a single frame and leave the
// viewport blank.  PNG happens to come back with duration=0, which is why
// it "just works" without this guard.
bool isStillImageSourcePath(const std::filesystem::path& path)
{
    auto ext = pathToUtf8(path.extension());
    for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".png"  || ext == ".jpg"  || ext == ".jpeg" || ext == ".bmp" ||
           ext == ".gif"  || ext == ".tif"  || ext == ".tiff" || ext == ".webp" ||
           ext == ".tga"  || ext == ".dds";
}
} // namespace

void SourceMonitor::refreshDragButtons(bool hasVideo, bool hasAudio)
{
    if (m_btnDragVideo) {
        m_btnDragVideo->setEnabled(hasVideo);
        m_btnDragVideo->setCursor(hasVideo ? Qt::OpenHandCursor
                                           : Qt::ArrowCursor);
    }
    if (m_btnDragAudio) {
        m_btnDragAudio->setEnabled(hasAudio);
        m_btnDragAudio->setCursor(hasAudio ? Qt::OpenHandCursor
                                           : Qt::ArrowCursor);
    }
}

void SourceMonitor::loadClip(uint64_t mediaHandle, MediaPool* pool)
{
    clearClip();

    if (!pool || !pool->isValid(mediaHandle))
        return;

    m_pool        = pool;
    m_mediaHandle = mediaHandle;
    m_hasClip     = true;
    m_audioOnly   = false;

    // Get clip info
    const auto info = pool->getInfo(mediaHandle);
    if (info)
    {
        m_audioOnly = (info->videoStreamIndex < 0);
        m_fps          = info->fps > 0.0 ? info->fps : 24.0;
        m_frameCount   = info->frameCount;
        m_clipDuration = std::llround(info->duration * 48000.0);

        // Treat still images uniformly regardless of how FFmpeg's image2
        // demuxer reports them.  JPG comes back with a tiny duration
        // (~0.04s) that would otherwise make the standalone duration
        // ~1920 ticks and leave the Source Monitor showing nothing useful;
        // PNG happens to report duration=0 already.  Normalise both to a
        // 5-second default and a single canonical frame.
        auto path = pool->getPath(mediaHandle);
        if (isStillImageSourcePath(path)) {
            m_clipDuration = static_cast<int64_t>(48000.0 * 5.0);
            m_frameCount   = 1;
        }

        m_controller->setFrameRate(m_fps);
        m_controller->setStandaloneDuration(m_clipDuration);
        m_miniTimeline->setDuration(m_clipDuration);
        m_miniTimeline->setFrameRate(m_fps);

        // Set clip name from file path; clip markers belong to that file.
        m_mediaPath = path;
        setClipName(QString::fromStdString(pathToUtf8(path.filename())));
    }

    // Show first frame (skip for audio-only — no video to decode)
    m_controller->seekTo(0);
    if (!m_audioOnly) {
        m_viewStack->setCurrentIndex(0); // video viewport
        updateFrameDisplay();
    } else {
        m_viewStack->setCurrentIndex(1); // waveform display
        m_waveformWidget->clear();
        updateTimecodeDisplay();
        updateWaveformSelection();
    }

    // Eagerly kick off async audio decode for video clips that have an
    // audio stream, so audio is ready when the user presses play. The
    // previous fully-lazy approach meant the FIRST play silently exited
    // (audio not loaded yet) and the user had to press play TWICE to hear
    // anything — and on the first press startSourceAudio bailed without
    // actually playing.
    m_audioSamples.reset();
    m_audioChannels = 0;
    m_audioLoadFailed = false;
    m_audioLoadInFlight = false;
    ++m_audioLoadGeneration;
    m_scrubAudioSamples.reset();
    m_scrubAudioChannels = 0;
    m_scrubAudioStartFrame = 0;
    ++m_waveformLoadGeneration;
    if (m_audioEngine && !m_audioOnly && info && info->audioStreamIndex >= 0)
        requestSourceAudioLoadAsync();
    if (m_audioOnly) {
        loadWaveformAsync();
    }

    // A still image / single-frame media has a video stream but no audio;
    // a .wav has audio but no video. Enable only the applicable buttons.
    const bool clipHasAudio = (info && info->audioStreamIndex >= 0);
    refreshDragButtons(/*hasVideo=*/!m_audioOnly, /*hasAudio=*/clipHasAudio);

    // The first updateFrameDisplay above returns no frame because getFrame()
    // for !scrubMode schedules an async prefetch and returns null. Without a
    // retry the viewport stays blank until the user does something that
    // triggers another paint — for stills that meant dropping a second time.
    // Run the poll timer briefly so subsequent ticks pick up the cached
    // frame the prefetch worker delivers. (Mirrors loadSequence's settle.)
    if (!m_audioOnly) {
        m_scrubSettleCounter = 100;  // ~1.6s of retries at 16ms
        if (!m_pollTimer->isActive())
            m_pollTimer->start();
    }
}

size_t SourceMonitor::sequenceIndex() const noexcept
{
    if (!m_seqTimelineGetter) return m_sequenceIndex;
    auto* seq = resolveSequenceTimeline();
    if (!seq) return std::numeric_limits<size_t>::max();
    if (auto* owner = seq->owningProject()) {
        for (size_t i = 0; i < owner->sequenceCount(); ++i)
            if (owner->sequence(i) == seq) return i;
        return std::numeric_limits<size_t>::max();
    }
    return m_sequenceIndex;
}

void SourceMonitor::loadSequence(size_t sequenceIndex, const QString& name,
                                 int64_t durationTicks, double fps,
                                 uint32_t sequenceWidth, uint32_t sequenceHeight,
                                 SequenceFrameProvider frameProvider,
                                 SequenceTimelineGetter timelineGetter)
{
    clearClip();

    m_isSequence      = true;
    m_sequenceIndex   = sequenceIndex;
    m_sequenceWidth   = sequenceWidth > 0 ? sequenceWidth : 1920;
    m_sequenceHeight  = sequenceHeight > 0 ? sequenceHeight : 1080;
    m_seqFrameProvider = std::move(frameProvider);
    m_seqTimelineGetter = std::move(timelineGetter);
    m_hasClip         = true;
    m_audioOnly       = false;
    m_fps             = fps > 0.0 ? fps : 24.0;
    m_clipDuration    = durationTicks;
    m_frameCount      = static_cast<int64_t>(
        (static_cast<double>(durationTicks) / 48000.0) * m_fps);

    m_controller->setFrameRate(m_fps);
    m_controller->setStandaloneDuration(m_clipDuration);
    m_miniTimeline->setDuration(m_clipDuration);
    m_miniTimeline->setFrameRate(m_fps);
    m_mediaPath.clear();
    setClipName(name);

    // Reset the sequence audio service so the first play rebuilds sources
    // from the (now-current) inner timeline rather than reusing stale state
    // from a previously-previewed sequence.
    if (m_seqAudioPlayback)
        m_seqAudioPlayback->reset();

    m_controller->seekTo(0);
    m_viewStack->setCurrentIndex(0); // video viewport
    updateFrameDisplay();

    // A sequence always has a (composited) video stream. Audio is only
    // available if the inner timeline actually has audio content — mirror
    // the nesting drop's innerHasAudio test.
    bool seqHasAudio = false;
    if (Timeline* inner = resolveSequenceTimeline()) {
        for (size_t ti = 0; ti < inner->trackCount() && !seqHasAudio; ++ti) {
            auto* trk = inner->track(ti);
            if (!trk || trk->type() != TrackType::Audio) continue;
            for (size_t ci = 0; ci < trk->clipCount(); ++ci) {
                auto* c = trk->clip(ci);
                if (c && c->isEnabled() &&
                    (dynamic_cast<AudioClip*>(c) ||
                     dynamic_cast<SequenceClip*>(c))) {
                    seqHasAudio = true; break;
                }
            }
        }
    }
    m_seqHasAudio = seqHasAudio;
    refreshDragButtons(/*hasVideo=*/true, /*hasAudio=*/seqHasAudio);

    // The first compositeFrame for the inner sequence usually returns an
    // empty frame because no clips are decoded yet. Kick the poll timer
    // with a long settle so prefetch can land and a real frame arrives
    // without the user having to scrub first. (Same mechanism the scrub
    // path uses; longer counter here = ~1.6s of retries at 16ms.)
    m_scrubSettleCounter = 100;
    if (!m_pollTimer->isActive())
        m_pollTimer->start();
}

#ifdef ROUNDTABLE_HAS_SPINE
void SourceMonitor::loadSpineClip(SpineClip* spineClip, CompositeService* compositeService)
{
    if (!spineClip || !compositeService) return;
    
    // Clear any previous clip
    clearClip();
    
    // Render first frame of the animation at preview size
    auto frame = compositeService->renderSpineClip(spineClip, 0, 960, 540);
    if (!frame || !frame->ensurePixels()) return;
    
    m_isSequence = true;
    m_hasClip = true;
    m_audioOnly = false;
    m_fps = 30.0;
    m_frameCount = 150;
    m_clipDuration = secondsToTicks(5.0);
    
    m_controller->setFrameRate(m_fps);
    m_controller->setStandaloneDuration(m_clipDuration);
    m_miniTimeline->setDuration(m_clipDuration);
    m_miniTimeline->setFrameRate(m_fps);
    m_mediaPath.clear();
    setClipName(QString::fromStdString(spineClip->label()));
    
    m_controller->seekTo(0);
    m_viewStack->setCurrentIndex(0);
    
    // Display the rendered frame directly
    if (m_viewport) {
        m_viewport->displayFrame(*frame);
        updateTimecodeDisplay();
    }

    // Spine characters are video-only.
    refreshDragButtons(/*hasVideo=*/true, /*hasAudio=*/false);
}
#endif // ROUNDTABLE_HAS_SPINE

void SourceMonitor::clearClip()
{
    m_pollTimer->stop();

    auto& mediaTasks = MediaTaskQueue::instance();
    mediaTasks.cancelOwner(m_audioTaskOwner);
    mediaTasks.cancelOwner(m_waveformTaskOwner);

    // Stop audio before stopping the controller (stopSourceAudio
    // restores the timeline's sync clock ownership of the AudioEngine).
    stopSourceAudio();
    m_audioSamples.reset();
    m_audioChannels = 0;
    m_audioLoadFailed = false;
    m_audioLoadInFlight = false;
    ++m_audioLoadGeneration;
    m_scrubAudioSamples.reset();
    m_scrubAudioChannels = 0;
    m_scrubAudioStartFrame = 0;
    ++m_waveformLoadGeneration;

    if (m_hasClip && m_controller)
        m_controller->stop();

    // NOTE: do NOT null m_pool here. It is a long-lived, non-owning pointer
    // to the app-wide MediaPool injected via setMediaPool() at startup (the
    // same lifetime model as ProgramMonitor, which never clears it). Nulling
    // it on clearClip() silently broke path-based drops: dragging an asset
    // from the Library (items carry handle 0 → loadFromPath()) did nothing,
    // while bin drags survived only via the dropReceived() handle fallback.
    m_mediaHandle  = 0;
    m_hasClip      = false;
    m_audioOnly    = false;
    m_isSequence   = false;
    m_sequenceIndex = 0;
    m_sequenceWidth = 1920;
    m_sequenceHeight = 1080;
    m_scrubQualityActive = false;
    m_seqHasAudio  = false;
    m_seqFrameProvider = nullptr;
    m_seqTimelineGetter = nullptr;
    if (m_seqAudioPlayback) {
        m_seqAudioPlayback->setTimeline(nullptr);
        m_seqAudioPlayback->reset();
    }
    m_frameCount   = 0;
    m_clipDuration = 0;
    m_fps          = 24.0;

    m_viewport->clearFrame();
    m_waveformWidget->clear();
    m_viewStack->setCurrentIndex(0);
    m_miniTimeline->setDuration(0);
    m_miniTimeline->clearInOutPoints();
    m_mediaPath.clear();
    setClipName(QString());
    m_timecodeLabel->setText(QStringLiteral("00:00:00:00"));

    // Nothing loaded — neither stream is draggable.
    refreshDragButtons(/*hasVideo=*/false, /*hasAudio=*/false);
}

// ═════════════════════════════════════════════════════════════════════════════
//  In / Out points
// ═════════════════════════════════════════════════════════════════════════════

void SourceMonitor::markIn()
{
    if (!m_hasClip) return;
    m_miniTimeline->setInPoint(currentTick());
    updateTimecodeDisplay();
    updateWaveformSelection();
    emit inOutChanged();
}

void SourceMonitor::markOut()
{
    if (!m_hasClip) return;
    m_miniTimeline->setOutPoint(currentTick());
    updateTimecodeDisplay();
    updateWaveformSelection();
    emit inOutChanged();
}

void SourceMonitor::clearInOut()
{
    m_miniTimeline->clearInOutPoints();
    updateTimecodeDisplay();
    updateWaveformSelection();
    emit inOutChanged();
}

int64_t SourceMonitor::inPoint() const noexcept
{
    return m_miniTimeline ? m_miniTimeline->inPoint() : -1;
}

int64_t SourceMonitor::outPoint() const noexcept
{
    return m_miniTimeline ? m_miniTimeline->outPoint() : -1;
}

bool SourceMonitor::hasInPoint() const noexcept
{
    return m_miniTimeline && m_miniTimeline->hasInPoint();
}

bool SourceMonitor::hasOutPoint() const noexcept
{
    return m_miniTimeline && m_miniTimeline->hasOutPoint();
}

int64_t SourceMonitor::selectedDuration() const noexcept
{
    return m_miniTimeline ? m_miniTimeline->selectedDuration() : 0;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Transport
// ═════════════════════════════════════════════════════════════════════════════

int64_t SourceMonitor::currentTick() const noexcept
{
    return m_controller ? m_controller->currentTick() : 0;
}

void SourceMonitor::scrubTo(int64_t tick)
{
    if (!m_hasClip || !m_controller) return;
    m_controller->seekTo(tick);
    updateFrameDisplay();
}

void SourceMonitor::scrubToFrame(int64_t frameNumber)
{
    if (!m_hasClip || m_fps <= 0.0) return;
    int64_t tick = static_cast<int64_t>((static_cast<double>(frameNumber) / m_fps) * 48000.0);
    scrubTo(tick);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Source region
// ═════════════════════════════════════════════════════════════════════════════

SourceMonitor::SourceRegion SourceMonitor::sourceRegion() const
{
    SourceRegion region;
    region.mediaHandle = m_mediaHandle;
    region.fps         = m_fps;

    if (hasInPoint())
        region.sourceIn = inPoint();
    else
        region.sourceIn = 0;

    if (hasOutPoint())
        region.sourceOut = outPoint();
    else
        region.sourceOut = m_clipDuration;

    region.duration = region.sourceOut - region.sourceIn;
    if (region.duration < 0) region.duration = 0;

    return region;
}

void SourceMonitor::updateWaveformSelection()
{
    if (!m_waveformWidget) return;
    if (!m_audioOnly || m_clipDuration <= 0 || (!hasInPoint() && !hasOutPoint())) {
        m_waveformWidget->clearSelection();
        return;
    }

    int64_t inTick = hasInPoint() ? inPoint() : 0;
    int64_t outTick = hasOutPoint() ? outPoint() : m_clipDuration;
    if (outTick < inTick) std::swap(inTick, outTick);

    double duration = static_cast<double>(m_clipDuration);
    double startRatio = std::clamp(static_cast<double>(inTick) / duration, 0.0, 1.0);
    double endRatio = std::clamp(static_cast<double>(outTick) / duration, 0.0, 1.0);
    m_waveformWidget->setSelectionRange(startRatio, endRatio);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Display
// ═════════════════════════════════════════════════════════════════════════════

void SourceMonitor::setClipName(const QString& name)
{
    m_clipName = name;
    emit clipChanged();
}

// ═════════════════════════════════════════════════════════════════════════════
//  Clip markers
// ═════════════════════════════════════════════════════════════════════════════

void SourceMonitor::setClipMarkers(const std::vector<Marker>& markers)
{
    m_clipMarkers = markers;
    std::vector<MarkerCue> cues;
    cues.reserve(markers.size());
    for (const Marker& m : markers)
        cues.push_back({m.time, m.color});
    m_miniTimeline->setMarkers(cues);
}

void SourceMonitor::requestAddMarker()
{
    if (!m_hasClip || m_mediaPath.empty()) return;
    emit addMarkerRequested(currentTick());
}

void SourceMonitor::showRulerContextMenu(const QPoint& globalPos)
{
    if (!m_hasClip || m_mediaPath.empty()) return;
    const int64_t tick = currentTick();
    const bool markerAtPlayhead = std::any_of(
        m_clipMarkers.begin(), m_clipMarkers.end(),
        [tick](const Marker& m) { return m.time == tick; });

    QMenu menu(this);
    QAction* add = menu.addAction(tr("Add Marker"));
    menu.addSeparator();
    QAction* clearCurrent = menu.addAction(tr("Clear Current Marker"));
    clearCurrent->setEnabled(markerAtPlayhead);
    QAction* clearAll = menu.addAction(tr("Clear All Markers"));
    clearAll->setEnabled(!m_clipMarkers.empty());

    QAction* chosen = menu.exec(globalPos);
    if (chosen == add)               requestAddMarker();
    else if (chosen == clearCurrent) emit clearMarkerRequested(tick);
    else if (chosen == clearAll)     emit clearAllMarkersRequested();
}

// ═════════════════════════════════════════════════════════════════════════════
//  Mute Source Monitor
// ═════════════════════════════════════════════════════════════════════════════

void SourceMonitor::setMuted(bool muted)
{
    if (m_muted == muted) return;
    m_muted = muted;
    if (m_btnMute && m_btnMute->isChecked() != muted)
        m_btnMute->setChecked(muted);

    // Apply to audio that is already playing.
    if (!m_audioEngine || !m_sourceAudioActive) return;
    if (!m_isSequence) {
        m_audioEngine->updateSourceLevels(kSourceAudioTrackId, 1.0f, 0.0f, muted);
    } else if (muted) {
        m_audioEngine->clearTrackSources();
    } else if (m_seqAudioPlayback) {
        m_seqAudioPlayback->invalidateSources();
        m_seqAudioPlayback->loadSources(/*allowBlockingMisses=*/false);
    }
}

QSize SourceMonitor::sizeHint() const
{
    return QSize(480, 400);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Slots
// ═════════════════════════════════════════════════════════════════════════════

void SourceMonitor::onScrub(int64_t tick)
{
    if (!m_hasClip) return;

    // Clicking or dragging this timeline is a manual transport action. Pause
    // source playback first so it cannot keep advancing (or keep ownership of
    // the shared AudioEngine) underneath the scrub.
    if (m_controller && m_controller->isPlaying())
        m_controller->pause();

    // Emit on the first scrub event of a sequence so the timeline can
    // halt its own playback for mutual exclusion.
    if (!m_scrubPending)
        emit scrubbed();

    // Coalesce decoding for the latest scrub target. The poll timer
    // (16 ms) will pick it up and do a single decode for the most
    // recent position, instead of one full-resolution precise-seek per
    // mouse-move event.  On long-GOP H.264 sources each precise seek is
    // 100-300 ms; without coalescing, dragging the playhead generates a
    // huge backlog and feels frozen.
    m_pendingScrubTick = tick;
    m_scrubPending     = true;
    // Commit transport position immediately so Play before the next timer tick
    // resumes here. Only decoding/audio scrub work should be deferred.
    m_controller->seekTo(tick);
    m_scrubQualityActive = true;

    // Start settle polling so late prefetch deliveries update the display
    // after the user stops scrubbing (poll timer is normally off when paused).
    m_scrubSettleCounter = 10; // ~160ms at 16ms interval
    if (!m_pollTimer->isActive())
        m_pollTimer->start();
}

void SourceMonitor::onPollTimer()
{
    if (!m_hasClip || !m_controller) return;

    // Drain any pending scrub: a single decode for the latest
    // mouse-move target, regardless of how many scrub events arrived
    // since the last poll.
    const bool hadPendingScrub = m_scrubPending;
    if (m_scrubPending) {
        m_scrubPending = false;
        scrubAudioAt(m_pendingScrubTick);
        emit playheadChanged(m_pendingScrubTick);
    }

    // The last settle cycle deliberately switches back to the selected
    // quality.  Scrub frames may be reduced, but a parked playhead must get a
    // true Full-tier still when Full is selected.
    if (!m_controller->isPlaying() && m_scrubQualityActive &&
        !hadPendingScrub && m_scrubSettleCounter <= 1) {
        m_scrubQualityActive = false;
    }

    (void)m_controller->pollPosition();
    updateFrameDisplay();

    // For sequence playback, periodically refresh the audio decode window
    // so audio keeps playing past the initial 16-second look-ahead — same
    // mechanism the main timeline uses via scheduleAudioPlaybackWindowRefresh.
    if (m_isSequence && m_sourceAudioActive && !m_muted && m_seqAudioPlayback &&
        m_seqAudioPlayback->needsPlaybackWindowRefresh() &&
        !m_seqAudioWindowRefreshScheduled) {
        m_seqAudioWindowRefreshScheduled = true;
        m_seqAudioPlayback->warmCacheAsync();
        QTimer::singleShot(0, this, [this]() {
            m_seqAudioWindowRefreshScheduled = false;
            if (m_destroying.load(std::memory_order_acquire)) return;
            if (m_seqAudioPlayback && m_seqAudioPlayback->needsPlaybackWindowRefresh())
                m_seqAudioPlayback->loadSources(/*allowBlockingMisses=*/false);
        });
    }

    // Stop polling if playback ended (but honour scrub settle window)
    if (!m_controller->isPlaying()) {
        if (m_scrubSettleCounter > 0) {
            --m_scrubSettleCounter;
        } else {
            m_pollTimer->stop();
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
//  Internal helpers
// ═════════════════════════════════════════════════════════════════════════════

void SourceMonitor::updateFrameDisplay()
{
    if (!m_hasClip || !m_controller) return;

    int64_t tick = m_controller->currentTick();
    m_miniTimeline->setPlayhead(tick);

    const bool playing = m_controller->isPlaying();
    const bool scrubPreview = !playing && m_scrubQualityActive;
    int resolutionIndex = m_playbackResCombo
        ? m_playbackResCombo->currentIndex()
        : QSettings().value(QStringLiteral("playback/resolutionIndex"), 1).toInt();
    resolutionIndex = std::clamp(resolutionIndex, 0, 3);
    int resolutionDivisor = 1 << resolutionIndex;
    ResolutionTier selectedTier = ResolutionTier::Full;
    if (resolutionIndex == 1)
        selectedTier = ResolutionTier::Half;
    else if (resolutionIndex >= 2)
        selectedTier = ResolutionTier::Quarter;

    ResolutionTier requestTier = selectedTier;
    if (scrubPreview) {
        resolutionDivisor = std::min(resolutionDivisor * 2, 8);
        if (requestTier == ResolutionTier::Full)
            requestTier = ResolutionTier::Half;
        else
            requestTier = ResolutionTier::Quarter;
    }

    if (m_audioOnly) {
        // Update waveform playhead position
        if (m_clipDuration > 0)
            m_waveformWidget->setPlayheadRatio(
                static_cast<double>(tick) / static_cast<double>(m_clipDuration));
        updateWaveformSelection();
    }
    else if (m_isSequence && m_seqFrameProvider)
    {
        const uint32_t outW = std::max(
            64u, m_sequenceWidth / static_cast<uint32_t>(resolutionDivisor));
        const uint32_t outH = std::max(
            36u, m_sequenceHeight / static_cast<uint32_t>(resolutionDivisor));
        auto frame = m_seqFrameProvider(
            tick, outW, outH, scrubPreview, requestTier,
            /*still=*/!playing && !scrubPreview);
        if (frame)
            m_viewport->displayFrame(frame);
    }
    else if (m_pool && m_pool->isValid(m_mediaHandle))
    {
        // Convert tick → frame number (round, don't truncate —
        // truncation produces off-by-one errors for non-integer
        // frame rates like 59.94fps where frame boundaries don't
        // align to integer ticks).
        int64_t frameNum = 0;
        if (m_fps > 0.0)
            frameNum = std::llround(
                (static_cast<double>(tick) / 48000.0) * m_fps);
        frameNum = std::clamp(frameNum, int64_t(0), std::max(int64_t(0), m_frameCount - 1));

        std::shared_ptr<CachedFrame> frame;
        if (m_mediaSources) {
            auto result = m_mediaSources->requestFrame({
                m_mediaHandle, frameNum,
                RenderRequestType::SourceMonitor,
                RenderQuality::Auto,
                (playing || scrubPreview)
                    ? RenderExactness::BestEffortAllowed
                    : RenderExactness::ExactRequired,
                requestTier
            });
            frame = result.frame;
        } else if (m_pool) {
            frame = playing
                ? m_pool->tryGetFrame(m_mediaHandle, frameNum, requestTier)
                : m_pool->getFrame(m_mediaHandle, frameNum, requestTier,
                                   /*scrubMode=*/true,
                                   /*forceExact=*/!scrubPreview);
        }
        if (frame) {
            frame->ensurePixels();
            m_viewport->displayFrame(*frame);
        }
    }

    updateTimecodeDisplay();

    // Update shuttle speed display
    if (m_shuttleSpeedLabel && m_controller) {
        double speed = m_controller->shuttleSpeed();
        if (m_controller->isPlaying() && speed != 0.0 && speed != 1.0) {
            QString speedText;
            if (speed == static_cast<int>(speed))
                speedText = QStringLiteral("%1x").arg(static_cast<int>(speed));
            else
                speedText = QStringLiteral("%1x").arg(speed, 0, 'g', 2);
            m_shuttleSpeedLabel->setText(speedText);
            m_shuttleSpeedLabel->show();
        } else {
            m_shuttleSpeedLabel->hide();
        }
    }

    emit playheadChanged(tick);
}

void SourceMonitor::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    // Mirror of ProgramMonitor::resizeEvent — see that file for the full
    // explanation of why repaint() + updateFrameDisplay() + a deferred
    // update() are all needed (Windows modal WM_SIZE loop suppresses
    // queued paint events while the dock still receives stale WM_PAINTs).
    auto forceRepaint = [this]() {
        repaint();
        if (auto* lay = layout()) {
            for (int i = 0; i < lay->count(); ++i) {
                auto* item = lay->itemAt(i);
                auto* w = item ? item->widget() : nullptr;
                if (!w || !w->isVisible()) continue;
                if (m_viewport && w == m_viewport->parentWidget()) continue;
                w->repaint();
            }
        }
    };
    forceRepaint();

    // Produce a fresh decoded frame at the new widget size so the viewport
    // content is correct during/after resize even when paused.  Without
    // this, the poll timer stops (when not playing) and the old stretched
    // frame remains — the "echo" effect.
    updateFrameDisplay();
    // Keep the poll timer alive briefly after resize to settle, so any
    // late decodes or paint corrections take effect.
    if (!m_controller->isPlaying()) {
        m_scrubSettleCounter = 10;
        if (!m_pollTimer->isActive())
            m_pollTimer->start();
    }

    QTimer::singleShot(0, this, [this]() {
        if (m_destroying.load(std::memory_order_acquire)) return;
        update();
        if (auto* lay = layout()) {
            for (int i = 0; i < lay->count(); ++i) {
                auto* item = lay->itemAt(i);
                auto* w = item ? item->widget() : nullptr;
                if (!w || !w->isVisible()) continue;
                if (m_viewport && w == m_viewport->parentWidget()) continue;
                w->update();
            }
        }
    });
}

void SourceMonitor::updateTimecodeDisplay()
{
    if (!m_controller) return;

    // Left timecode: current playhead position (updates every scrub /
    // play tick). Without this the label was stuck at 00:00:00:00 the
    // entire session.
    if (m_timecodeLabel && !m_timecodeEdit->isVisible()) {
        m_timecodeLabel->setText(QString::fromStdString(
            m_controller->currentTimecodeString()));
    }

    // Right timecode: if the user marked in/out, show the selected
    // range duration; otherwise show the full clip duration (Premiere
    // parity).
    if (m_durationLabel) {
        const int64_t sel = m_miniTimeline ? m_miniTimeline->selectedDuration() : 0;
        const int64_t shown = (sel > 0) ? sel : m_controller->durationTicks();
        auto dur = tickToTimecode(shown, m_controller->frameRate());
        m_durationLabel->setText(QString::fromStdString(dur.toString()));
    }
}
} // namespace rt
