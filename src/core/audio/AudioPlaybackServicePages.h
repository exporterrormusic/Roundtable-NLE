/*
 * AudioPlaybackServicePages.h — the audio window and decode-page grid shared
 * by AudioPlaybackServiceLoad.cpp (loadSources reads pages from the decode
 * cache) and AudioPlaybackServiceCache.cpp (the warm-up thread fills it).
 * Both sides must cut the same pages under the same keys, so these live here
 * once. Internal to AudioPlaybackService.
 */
#pragma once

#include "audio/TimelineAudioMix.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace rt::audio_pages {

/// Timeline audio kept loaded behind and ahead of the playhead (48 kHz ticks).
constexpr int64_t kTimelineAudioWindowBehindFrames = 4 * 48000;
constexpr int64_t kTimelineAudioWindowAheadFrames  = 16 * 48000;
/// Source frames in one cached decode page.
constexpr int64_t kAudioDecodePageFrames           = 4 * 48000;

struct CachedAudioPageRequest {
    std::string path;
    std::string cacheKey;
    int64_t startFrame{0};
    int64_t frameCount{0};
    int      audioStreamOrdinal{-1};
};

/// Decode-page cache key. The audio-stream ordinal is part of the key so two
/// clips on different streams of one file never alias.
inline std::string makeAudioPageCacheKey(const std::string& path, int audioStreamOrdinal,
                                         int64_t startFrame)
{
    return path + "|" + std::to_string(audioStreamOrdinal) + "|" + std::to_string(startFrame);
}

/// The pages covering source frames [startFrame, startFrame + frameCount).
inline std::vector<CachedAudioPageRequest> makeAudioPageRequests(const std::string& path,
                                                                 int audioStreamOrdinal,
                                                                 int64_t startFrame,
                                                                 int64_t frameCount)
{
    std::vector<CachedAudioPageRequest> requests;
    if (path.empty() || frameCount <= 0) return requests;

    const int64_t regionStartFrame = std::max<int64_t>(0, startFrame);
    const int64_t regionEndFrame   = regionStartFrame + frameCount;
    const int64_t firstPageStart   = (regionStartFrame / kAudioDecodePageFrames) * kAudioDecodePageFrames;

    for (int64_t pageStart = firstPageStart; pageStart < regionEndFrame; pageStart += kAudioDecodePageFrames) {
        requests.push_back(CachedAudioPageRequest{
            path,
            makeAudioPageCacheKey(path, audioStreamOrdinal, pageStart),
            pageStart,
            kAudioDecodePageFrames,
            audioStreamOrdinal
        });
    }
    return requests;
}

/// The window of timeline audio to keep loaded with the playhead at `tick`.
inline timeline_audio::TimelineAudioWindow timelineAudioWindowForTick(int64_t tick)
{
    timeline_audio::TimelineAudioWindow window;
    window.startFrame = std::max<int64_t>(0, tick - kTimelineAudioWindowBehindFrames);
    window.endFrame   = std::max(window.startFrame + 1, tick + kTimelineAudioWindowAheadFrames);
    return window;
}

} // namespace rt::audio_pages
