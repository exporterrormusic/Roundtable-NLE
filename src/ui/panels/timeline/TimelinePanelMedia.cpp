// Source waveforms for the timeline. The track renderer does not display
// filmstrip thumbnails, so it does not schedule any video decoding here.
#include "panels/timeline/TimelinePanel.h"
#include "MediaTaskQueue.h"
#include "PathUtils.h"
#include "audio/AudioFile.h"
#include "timeline/AudioClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"

#include <QDir>
#include <QFileInfo>
#include <QPointer>

namespace rt {
namespace {

std::string waveformPath(const std::string& path)
{
    auto full = QDir::cleanPath(QFileInfo(QString::fromStdString(path)).absoluteFilePath());
#ifdef _WIN32
    full = full.toCaseFolded();
#endif
    return full.toStdString();
}

std::string waveformKey(const std::string& normalizedPath, int stream)
{
    return normalizedPath + "|" + std::to_string(stream);
}

} // namespace

void TimelinePanel::loadWaveforms()
{
    // Rebuild small views, never the source arrays. Re-evaluate the source
    // even for a known ID: stream edits, undo and relinks can reuse the ID.
    m_waveformPeaks.clear();
    m_waveformSubscribers.clear();
    if (!m_timeline) return;

    struct Request {
        std::string path;
        int stream;
        bool visible;
    };
    std::unordered_map<std::string, Request> requests;
    std::unordered_map<std::string, std::string> normalized;
    for (size_t ti = 0; ti < m_timeline->trackCount(); ++ti) {
        const auto* track = m_timeline->track(ti);
        if (!track || track->type() != TrackType::Audio) continue;
        for (size_t ci = 0; ci < track->clipCount(); ++ci) {
            const auto* audio = dynamic_cast<const AudioClip*>(track->clip(ci));
            if (!audio || !audio->isEnabled() || audio->mediaPath().empty()) continue;
            const auto& path = audio->mediaPath();
            auto [it, inserted] = normalized.try_emplace(path);
            if (inserted) it->second = waveformPath(path);
            const int stream = audio->audioStreamIndex();
            const auto key = waveformKey(it->second, stream);
            m_waveformSubscribers[key].push_back({ti, ci, audio->id()});
            if (const auto cached = m_waveformByPath.find(key); cached != m_waveformByPath.end()) {
                m_waveformPeaks.emplace(audio->id(), cached->second);
            } else if (!m_failedWaveformPaths.contains(key)) {
                auto& request = requests.try_emplace(key, path, stream, false).first->second;
                request.visible |= m_layoutEngine.isRangeVisible(audio->timelineIn(), audio->timelineOut());
            }
        }
    }
    std::erase_if(m_waveformByPath, [this](const auto& entry) {
        return !m_waveformSubscribers.contains(entry.first);
    });
    std::erase_if(m_failedWaveformPaths, [this](const auto& key) {
        return !m_waveformSubscribers.contains(key);
    });
    for (const auto& [key, request] : requests)
        queueWaveformLoad(key, request.path, request.stream, request.visible);
}

void TimelinePanel::invalidateClipWaveform(uint64_t clipId)
{
    m_waveformPeaks.erase(clipId);
    loadWaveforms();
    for (const auto& [key, subscribers] : m_waveformSubscribers) {
        for (const auto& sub : subscribers) {
            if (sub.clipId == clipId && sub.track < m_trackWidgets.size() && m_trackWidgets[sub.track]) {
                m_trackWidgets[sub.track]->update();
                return;
            }
        }
    }
}

void TimelinePanel::refreshMediaWaveform(const std::filesystem::path& changedPath)
{
    if (changedPath.empty()) return;
    const auto prefix = waveformPath(pathToUtf8(changedPath)) + "|";
    const auto affected = [&](const auto& entry) { return entry.first.starts_with(prefix); };
    if (std::none_of(m_waveformSubscribers.begin(), m_waveformSubscribers.end(), affected)) return;

    // The media watcher defines a new revision even if file size and time
    // happen to match. Do not attach to a decode of the previous revision.
    ++m_waveformLoadGeneration;
    m_pendingWaveformPaths.clear();
    MediaTaskQueue::instance().cancelOwner(m_waveformTaskOwner);
    std::erase_if(m_waveformByPath, affected);
    std::erase_if(m_failedWaveformPaths, [&](const auto& key) { return key.starts_with(prefix); });
    for (const auto& [key, subscribers] : m_waveformSubscribers) {
        if (!key.starts_with(prefix)) continue;
        size_t previous = size_t(-1);
        for (const auto& sub : subscribers) {
            if (sub.track != previous && sub.track < m_trackWidgets.size() && m_trackWidgets[sub.track])
                m_trackWidgets[sub.track]->update();
            previous = sub.track;
        }
    }
    loadWaveforms();
}

void TimelinePanel::queueWaveformLoad(const std::string& key, const std::string& path,
                                      int audioStreamOrdinal, bool visible)
{
    const auto generation = m_waveformLoadGeneration;
    const auto taskKey = "timeline:48000:480:" + std::to_string(generation) + ":" + key;
    const auto priority = visible ? MediaTaskQueue::Priority::Visible
                                  : MediaTaskQueue::Priority::Background;
    if (!m_pendingWaveformPaths.insert(key).second) {
        if (visible) MediaTaskQueue::instance().promote(taskKey, priority);
        return;
    }

    QPointer<TimelinePanel> self(this);
    using Result = MediaTaskQueue::Result<TimelineWaveform>;
    const bool accepted = MediaTaskQueue::instance().submit<TimelineWaveform>(
        m_waveformTaskOwner, taskKey, priority,
        [path, audioStreamOrdinal](std::stop_token stop) {
            if (stop.stop_requested()) return Result::failure("canceled");
            AudioFile file;
            if (!file.open(path, audioStreamOrdinal)) return Result::failure("could not open audio source");
            if (stop.stop_requested()) return Result::failure("canceled");
            std::vector<float> peaks;
            if (file.buildPeakEnvelopeResampled(48000, 480, peaks) == 0 || peaks.empty())
                return Result::failure("audio source produced no waveform peaks");
            if (stop.stop_requested()) return Result::failure("canceled");
            return Result::success(TimelineWaveform(std::move(peaks)));
        },
        [self, generation, key](Result result) {
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, generation, key, peaks = std::move(result.value)] {
                if (self) self->applyWaveformPeaks(generation, key, peaks);
            }, Qt::QueuedConnection);
        });
    if (!accepted) m_pendingWaveformPaths.erase(key);
}

void TimelinePanel::applyWaveformPeaks(uint64_t generation, const std::string& key,
                                       TimelinePeaks peaks)
{
    if (generation != m_waveformLoadGeneration || !m_timeline) return;
    m_pendingWaveformPaths.erase(key);
    const auto group = m_waveformSubscribers.find(key);
    if (group == m_waveformSubscribers.end()) return;
    if (!peaks || !peaks->size()) {
        m_failedWaveformPaths.insert(key);
        return;
    }

    // Subscribers contain positions and IDs only. Undo and sequence changes
    // may have replaced the original model objects while the worker ran.
    size_t previous = size_t(-1);
    std::string lastPath;
    std::string normalized;
    for (const auto& sub : group->second) {
        const auto* track = m_timeline->track(sub.track);
        const auto* audio = track ? dynamic_cast<const AudioClip*>(track->clip(sub.clipIndex)) : nullptr;
        if (!audio || audio->id() != sub.clipId || !audio->isEnabled()) continue;
        if (lastPath != audio->mediaPath()) {
            lastPath = audio->mediaPath();
            normalized = waveformPath(lastPath);
        }
        if (waveformKey(normalized, audio->audioStreamIndex()) != key) continue;
        m_waveformPeaks[sub.clipId] = peaks;
        if (sub.track != previous && sub.track < m_trackWidgets.size() && m_trackWidgets[sub.track])
            m_trackWidgets[sub.track]->update();
        previous = sub.track;
    }
    if (previous != size_t(-1)) {
        m_failedWaveformPaths.erase(key);
        m_waveformByPath[key] = std::move(peaks);
    }
}

} // namespace rt
