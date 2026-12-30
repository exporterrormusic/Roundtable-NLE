#pragma once

#include "timeline/ClipVisibleRange.h"
#include "timeline/Timeline.h"

namespace rt {

// The out point is exclusive. A visual adjustment there belongs to the
// final displayed frame, on the sequence grid (even for an unaligned in
// point). Keep sample precision for audio and the full dissolve handles.
inline int64_t keyframeEditTick(const Clip& clip, const Timeline* timeline,
                                std::pair<int64_t, int64_t> range, int64_t local,
                                const KeyframeTrack<float>* track = nullptr)
{
    auto [first, last] = range;
    if (clip.clipType() != ClipType::Audio && last == clip.duration() && last > 0) {
        const auto grid = timeline ? timeline->settings().frameGrid() : Settings{}.frameGrid();
        last = std::max<int64_t>(0, frameStartAtOrBefore(clip.timelineOut() - 1, grid)
                                    - clip.timelineIn());
        // Older projects may have a key exactly at the cut. Reuse it when
        // it is the only endpoint instead of manufacturing a second one.
        if (track && local >= last && track->hasKeyframeAt(clip.duration()) &&
            !track->hasKeyframeAt(last))
            return clip.duration();
    }
    return std::clamp(local, first, last);
}

} // namespace rt
