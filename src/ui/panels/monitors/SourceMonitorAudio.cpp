/*
 * SourceMonitorAudio.cpp -- waveform + source/sequence/scrub audio.
 * Extracted from SourceMonitor.cpp (behavior-preserving).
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
#include "panels/monitors/SourceAudioData.h"
#include "PathUtils.h"
#include <QTemporaryDir>
#include <fstream>
#include "audio/AudioEngine.h"
#include "audio/AudioPlaybackService.h"
#include "playback/AVSyncClock.h"
#include "timeline/Timeline.h"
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
#include <QMouseEvent>
#include <QComboBox>
#include <QSettings>
#include <QPainter>
#include <QPointer>
#include <QResizeEvent>
#include <QTimer>
#include <QTreeWidget>
#include <QApplication>

#include <algorithm>
#include <cmath>

namespace rt {

namespace {
constexpr int64_t kSourceScrubPreRollFrames  = 4096;
constexpr int64_t kSourceScrubPostRollFrames = 8192;
constexpr int64_t kSourceScrubMinFrames      = 4096;

struct SourceWaveformResult {
    std::vector<float> peaks;
    uint16_t channels{1};
};

std::string sourceTaskPath(const std::filesystem::path& path)
{
    const auto generic = path.lexically_normal().generic_u8string();
    return std::string(reinterpret_cast<const char*>(generic.data()), generic.size());
}

} // namespace

bool loadSourceAudioSamples(const std::filesystem::path& filePath,
                            SourceAudioResult& output, std::stop_token stop, size_t maxSamples)
{
    if (stop.stop_requested()) return false;
    output.samples.reset();
    output.scratch.reset();
    AudioFile file;
    if (!file.open(filePath)) return false;
    const auto channels = file.info().channels;
    if (!channels) return false;
    output.channels = channels;

    // Bound resident decode buffers even when a VBR file understates its
    // duration. The resampler and sample order are identical on both paths.
    std::vector<float> heap;
    std::filesystem::path path;
    std::ofstream stream;
    bool diskFailed = false;
    const auto frames = file.readAllResampledStreaming(48000,
        [&](const float* samples, int64_t count) {
            if (stop.stop_requested()) return false;
            const auto size = static_cast<size_t>(count) * channels;
            if (!output.scratch && heap.size() + size <= maxSamples) {
                heap.insert(heap.end(), samples, samples + size);
                return true;
            }
            if (!output.scratch) {
                output.scratch = std::make_unique<QTemporaryDir>();
                if (!output.scratch->isValid()) {
                    diskFailed = true;
                    return false;
                }
                path = utf8ToPath(output.scratch->filePath("source.f32").toStdString());
                stream.open(path, std::ios::binary);
                if (!heap.empty()) {
                    stream.write(reinterpret_cast<const char*>(heap.data()),
                                 static_cast<std::streamsize>(heap.size() * sizeof(float)));
                    std::vector<float>().swap(heap);
                }
            }
            stream.write(reinterpret_cast<const char*>(samples),
                         static_cast<std::streamsize>(size * sizeof(float)));
            diskFailed = !stream;
            return !diskFailed;
        });
    if (stop.stop_requested()) return false;
    if (!output.scratch) {
        if (frames <= 0 || heap.empty()) return false;
        output.samples = SampleBuffer(std::move(heap));
        return true;
    }

    if (stream.is_open()) stream.close();
    if (!diskFailed && frames <= 0) return false;
    if (!diskFailed && stream)
        output.samples = SampleBuffer::mapFile(path, 0, static_cast<uint64_t>(frames) * channels);
    if (output.samples.empty()) {
        // Keep the existing heap fallback on full or read-only scratch volumes.
        output.scratch.reset();
        AudioFile retry;
        if (stop.stop_requested() || !retry.open(filePath)) return false;
        output.samples = SampleBuffer(retry.readAllResampled(48000));
        if (output.samples.empty()) return false;
    }
    return true;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Waveform loading
// ═════════════════════════════════════════════════════════════════════════════

void SourceMonitor::loadWaveformAsync()
{
    if (!m_pool || !m_pool->isValid(m_mediaHandle)) return;

    auto filePath = m_mediaSources
        ? m_mediaSources->sourceInfo(m_mediaHandle).value().path
        : m_pool->getPath(m_mediaHandle);
    if (filePath.empty()) return;

    const auto pathStr = filePath;
    QPointer<SourceMonitor> self(this);
    QPointer<WaveformDisplayWidget> widget(m_waveformWidget);
    const bool audioOnly = m_audioOnly;
    const uint64_t generation = m_waveformLoadGeneration;

    const std::string taskKey = "waveform:48000:256:" +
        sourceTaskPath(pathStr) + "|-1";
    MediaTaskQueue::instance().submit<SourceWaveformResult>(
        m_waveformTaskOwner, taskKey, MediaTaskQueue::Priority::Interactive,
        [pathStr](std::stop_token stop) {
            if (stop.stop_requested())
                return MediaTaskQueue::Result<SourceWaveformResult>::failure("canceled");

            AudioFile file;
            if (!file.open(pathStr))
                return MediaTaskQueue::Result<SourceWaveformResult>::failure(
                    "could not open source-monitor audio");
            if (stop.stop_requested())
                return MediaTaskQueue::Result<SourceWaveformResult>::failure("canceled");

            SourceWaveformResult output;
            output.channels = std::max<uint16_t>(1, file.info().channels);
            constexpr int kPeakWindow = 256;
            if (file.buildPeakEnvelopeResampled(48000, kPeakWindow, output.peaks) == 0 ||
                output.peaks.empty()) {
                return MediaTaskQueue::Result<SourceWaveformResult>::failure(
                    "source-monitor audio produced no waveform peaks");
            }
            return MediaTaskQueue::Result<SourceWaveformResult>::success(std::move(output));
        },
        [self, widget, audioOnly, generation](
            MediaTaskQueue::Result<SourceWaveformResult> result) mutable {
            if (!result.succeeded()) return;
            QMetaObject::invokeMethod(QCoreApplication::instance(), [self, widget, audioOnly, generation,
                                             result = std::move(result)]() mutable {
                if (!self || !widget ||
                    self->m_waveformLoadGeneration != generation) return;
                if (audioOnly)
                    widget->setPeaks(result.value->peaks,
                                     result.value->channels);
            }, Qt::QueuedConnection);
        });
}

bool SourceMonitor::ensureSourceAudioLoaded()
{
    if (m_audioSamples && !m_audioSamples->empty() && m_audioChannels > 0) {
        return true;
    }
    if (m_audioLoadFailed || !m_pool || !m_pool->isValid(m_mediaHandle)) {
        return false;
    }

    requestSourceAudioLoadAsync();
    return false;
}

void SourceMonitor::requestSourceAudioLoadAsync()
{
    if (m_audioLoadInFlight || m_audioLoadFailed || !m_pool || !m_pool->isValid(m_mediaHandle)) {
        return;
    }

    const auto filePath = m_mediaSources
        ? m_mediaSources->sourceInfo(m_mediaHandle).value().path
        : m_pool->getPath(m_mediaHandle);
    if (filePath.empty()) {
        m_audioLoadFailed = true;
        return;
    }

    m_audioLoadInFlight = true;
    const uint64_t generation = m_audioLoadGeneration;
    QPointer<SourceMonitor> self(this);

    const std::string taskKey = "audio:48000:all:" +
        sourceTaskPath(filePath) + "|-1";
    const bool accepted = MediaTaskQueue::instance().submit<SourceAudioResult>(
        m_audioTaskOwner, taskKey, MediaTaskQueue::Priority::Interactive,
        [filePath](std::stop_token stop) {
            if (stop.stop_requested())
                return MediaTaskQueue::Result<SourceAudioResult>::failure("canceled");

            SourceAudioResult output;
            if (!loadSourceAudioSamples(filePath, output, stop))
                return MediaTaskQueue::Result<SourceAudioResult>::failure(
                    "could not decode source-monitor audio");
            if (stop.stop_requested())
                return MediaTaskQueue::Result<SourceAudioResult>::failure("canceled");
            return MediaTaskQueue::Result<SourceAudioResult>::success(std::move(output));
        },
        [self, generation](MediaTaskQueue::Result<SourceAudioResult> result) mutable {
            QMetaObject::invokeMethod(QCoreApplication::instance(), [self, generation,
                                             result = std::move(result)]() mutable {
                if (!self || self->m_audioLoadGeneration != generation) {
                    return;
                }

                self->m_audioLoadInFlight = false;
                if (!result.succeeded() || result.value->samples.empty() ||
                    result.value->channels == 0) {
                    self->m_audioLoadFailed = true;
                    return;
                }

                self->m_audioSamples = std::shared_ptr<const SampleBuffer>(
                    result.value, &result.value->samples);
                self->m_audioChannels = result.value->channels;
                self->m_audioLoadFailed = false;

                if (self->m_controller && self->m_controller->isPlaying() &&
                    self->m_audioEngine && !self->m_sourceAudioActive) {
                    self->startSourceAudio();
                }
            }, Qt::QueuedConnection);
        });
    if (!accepted) m_audioLoadInFlight = false;
}

bool SourceMonitor::ensureScrubAudioLoaded(int64_t frame, int64_t durationFrames)
{
    if (m_audioSamples && !m_audioSamples->empty() && m_audioChannels > 0) {
        return true;
    }

    if (!m_pool || !m_pool->isValid(m_mediaHandle) || m_audioLoadFailed) {
        return false;
    }

    const int64_t neededStart = std::max<int64_t>(0, frame);
    if (m_scrubAudioSamples && !m_scrubAudioSamples->empty() && m_scrubAudioChannels > 0) {
        const int64_t cachedFrames = static_cast<int64_t>(m_scrubAudioSamples->size() / m_scrubAudioChannels);
        const int64_t cachedEnd = m_scrubAudioStartFrame + cachedFrames;
        if (neededStart >= m_scrubAudioStartFrame &&
            (neededStart + durationFrames) <= cachedEnd) {
            return true;
        }
    }

    const auto filePath = m_mediaSources
        ? m_mediaSources->sourceInfo(m_mediaHandle).value().path
        : m_pool->getPath(m_mediaHandle);
    if (filePath.empty()) {
        m_audioLoadFailed = true;
        return false;
    }

    AudioFile file;
    if (!file.open(filePath)) {
        m_audioLoadFailed = true;
        return false;
    }

    uint16_t channels = file.info().channels;
    if (channels == 0) {
        channels = 1;
    }

    const int64_t windowStart = std::max<int64_t>(0, frame - kSourceScrubPreRollFrames);
    const int64_t windowFrames = std::max<int64_t>(
        durationFrames + kSourceScrubPreRollFrames + kSourceScrubPostRollFrames,
        kSourceScrubMinFrames);

    std::vector<float> samples;
    const int64_t framesRead = file.readRegionResampled(windowStart, windowFrames, 48000, samples);
    if (framesRead <= 0 || samples.empty()) {
        return false;
    }

    m_scrubAudioSamples = std::make_shared<std::vector<float>>(std::move(samples));
    m_scrubAudioChannels = channels;
    m_scrubAudioStartFrame = windowStart;
    requestSourceAudioLoadAsync();
    return true;
}

void SourceMonitor::startSourceAudio()
{
    if (!m_audioEngine) return;
    if (m_sourceAudioActive) return;

    if (m_isSequence) {
        startSequenceAudio();
        return;
    }

    if (!ensureSourceAudioLoaded()) return;

    // Detach the timeline's sync clock so audioEngine->play() won't
    // start/stop/reset the timeline position.
    m_savedSyncClock = m_audioEngine->syncClock();
    m_audioEngine->setSyncClock(nullptr);
    m_sourceAudioActive = true;

    emit playbackStarted();

    // Load source clip audio into the engine
    loadSourceAudio();

    // Match audio speed to controller shuttle speed
    double speed = m_controller->shuttleSpeed();
    if (speed == 0.0) speed = 1.0;
    m_audioEngine->setPlaybackSpeed(speed);

    // Seek audio to current playhead
    int64_t tick = m_controller->currentTick();
    int64_t frame = static_cast<int64_t>(
        static_cast<double>(tick) / 48000.0 * m_audioEngine->sampleRate());
    m_audioEngine->seekToFrame(frame);
    m_audioEngine->play();
}

void SourceMonitor::stopSourceAudio()
{
    if (!m_audioEngine || !m_sourceAudioActive) return;

    if (m_isSequence) {
        stopSequenceAudio();
        return;
    }

    m_audioEngine->pause();
    m_audioEngine->setPlaybackSpeed(1.0);  // Reset to normal speed
    m_audioEngine->clearTrackSources();
    m_audioEngine->resetStretchers();

    // Restore the timeline's sync clock
    m_audioEngine->setSyncClock(m_savedSyncClock);
    m_savedSyncClock = nullptr;
    m_sourceAudioActive = false;
}

Timeline* SourceMonitor::resolveSequenceTimeline() const
{
    if (!m_isSequence || !m_seqTimelineGetter) return nullptr;
    return m_seqTimelineGetter();
}

void SourceMonitor::startSequenceAudio()
{
    if (!m_audioEngine || !m_seqAudioPlayback) return;
    if (m_sourceAudioActive) return;

    Timeline* innerTimeline = resolveSequenceTimeline();
    // Mark active and emit playbackStarted even when the inner timeline has
    // no audio clips — playbackStarted is also what halts the main
    // timeline's playback (see TimelineWorkspacePanelsCreate). Without it,
    // dragging a silent sequence into the source monitor would leave the
    // main timeline's audio playing.
    m_savedSyncClock = m_audioEngine->syncClock();
    m_audioEngine->setSyncClock(nullptr);
    m_sourceAudioActive = true;

    emit playbackStarted();

    if (!innerTimeline) {
        // Nothing to play — leave engine paused but in source-monitor mode
        // so stopSequenceAudio() correctly restores the timeline sync clock
        // when the user pauses.
        return;
    }

    // Build track sources from the inner sequence (mirroring how the main
    // timeline drives audio via its own AudioPlaybackService instance).
    m_seqAudioPlayback->setTimeline(innerTimeline);
    m_seqAudioPlayback->setAudioEngine(m_audioEngine);
    m_seqAudioPlayback->setPlaybackController(m_controller.get());
    m_seqAudioPlayback->invalidateSources();
    if (!m_muted)   // Mute Source Monitor: play on, but with no sources
        m_seqAudioPlayback->loadSources(/*allowBlockingMisses=*/true);

    // Match audio speed to controller shuttle speed
    double speed = m_controller->shuttleSpeed();
    if (speed == 0.0) speed = 1.0;
    m_audioEngine->setPlaybackSpeed(speed);

    // Seek audio engine to current playhead
    int64_t tick = m_controller->currentTick();
    int64_t frame = static_cast<int64_t>(
        static_cast<double>(tick) / 48000.0 * m_audioEngine->sampleRate());
    m_audioEngine->seekToFrame(frame);
    m_audioEngine->play();
}

void SourceMonitor::stopSequenceAudio()
{
    if (!m_audioEngine || !m_sourceAudioActive) return;

    m_audioEngine->pause();
    m_audioEngine->setPlaybackSpeed(1.0);
    m_audioEngine->clearTrackSources();
    m_audioEngine->resetStretchers();

    if (m_seqAudioPlayback)
        m_seqAudioPlayback->invalidateSources();

    m_audioEngine->setSyncClock(m_savedSyncClock);
    m_savedSyncClock = nullptr;
    m_sourceAudioActive = false;
}

void SourceMonitor::loadSourceAudio()
{
    if (!m_audioEngine || !ensureSourceAudioLoaded())
        return;

    AudioTrackSource src;
    src.trackId     = kSourceAudioTrackId;
    src.sampleLease = {m_audioSamples, m_audioSamples->data()};
    src.samples     = m_audioSamples->data();
    src.totalFrames = static_cast<int64_t>(m_audioSamples->size() / m_audioChannels);
    src.startFrame  = 0;
    src.channels    = m_audioChannels;
    src.sampleRate  = 48000;
    src.volume      = 1.0f;
    src.pan         = 0.0f;
    src.muted       = m_muted;
    src.solo        = false;

    m_audioEngine->setTrackSources({src});
}

void SourceMonitor::scrubAudioAt(int64_t tick)
{
    if (!m_audioEngine || m_muted)
        return;

    const int64_t frame = static_cast<int64_t>(
        static_cast<double>(tick) / 48000.0 * m_audioEngine->sampleRate());
    constexpr int64_t scrubDurationFrames = 2048;

    // Sequence preview: build track sources from the inner timeline (same
    // path startSequenceAudio uses) and let AudioEngine::scrub play a short
    // burst from those mixed sources.
    if (m_isSequence) {
        if (!m_seqAudioPlayback) return;

        Timeline* innerTimeline = resolveSequenceTimeline();
        if (!innerTimeline) return;

        const bool wasActive = m_sourceAudioActive;
        if (!wasActive) {
            m_savedSyncClock = m_audioEngine->syncClock();
            m_audioEngine->setSyncClock(nullptr);
        }

        m_seqAudioPlayback->setTimeline(innerTimeline);
        m_seqAudioPlayback->setAudioEngine(m_audioEngine);
        m_seqAudioPlayback->setPlaybackController(m_controller.get());
        m_seqAudioPlayback->ensureSourcesLoaded();

        m_audioEngine->scrub(frame, scrubDurationFrames);

        if (!wasActive) {
            m_audioEngine->setSyncClock(m_savedSyncClock);
            m_savedSyncClock = nullptr;
        }
        return;
    }

    if (!ensureScrubAudioLoaded(frame, scrubDurationFrames)) {
        return;
    }

    AudioTrackSource src;
    src.trackId = kSourceAudioTrackId;
    src.startFrame = 0;
    src.sampleRate = 48000;
    src.volume = 1.0f;
    src.pan = 0.0f;
    src.muted = false;
    src.solo = false;

    int64_t localFrame = frame;
    if (m_audioSamples && !m_audioSamples->empty() && m_audioChannels > 0) {
        src.sampleLease = {m_audioSamples, m_audioSamples->data()};
        src.samples = m_audioSamples->data();
        src.totalFrames = static_cast<int64_t>(m_audioSamples->size() / m_audioChannels);
        src.channels = m_audioChannels;
    } else {
        src.sampleBuffer = m_scrubAudioSamples;
        src.samples = m_scrubAudioSamples ? m_scrubAudioSamples->data() : nullptr;
        src.totalFrames = (m_scrubAudioSamples && m_scrubAudioChannels > 0)
            ? static_cast<int64_t>(m_scrubAudioSamples->size() / m_scrubAudioChannels)
            : 0;
        src.channels = m_scrubAudioChannels;
        localFrame = std::max<int64_t>(0, frame - m_scrubAudioStartFrame);
    }

    if (!src.samples || src.totalFrames <= 0 || src.channels == 0) {
        return;
    }

    // Temporarily detach sync clock, load sources, scrub, then restore
    if (!m_sourceAudioActive) {
        m_savedSyncClock = m_audioEngine->syncClock();
        m_audioEngine->setSyncClock(nullptr);
        m_audioEngine->setTrackSources({src});
    }

    m_audioEngine->scrub(localFrame, scrubDurationFrames);

    if (!m_sourceAudioActive) {
        // Restore after scrub burst finishes — scrub is async so we just
        // restore the clock pointer; the callback will stop on its own.
        m_audioEngine->setSyncClock(m_savedSyncClock);
        m_savedSyncClock = nullptr;
    }
}
} // namespace rt
