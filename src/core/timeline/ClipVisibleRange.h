#pragma once

#include "timeline/Clip.h"
#include "timeline/Track.h"
#include "timeline/Transition.h"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace rt {

/// The clip-local ticks [first, second] over which `clip` is drawn: its own
/// [0, duration], widened by cross-dissolves that keep it on screen past its
/// cut (the transition's handles, as in Premiere). The outgoing clip runs on
/// to the transition's end (second > duration); the incoming one starts at the
/// transition's start (first < 0). The compositor renders and evaluates
/// keyframes there (activeClipsWithTransitionPeers), so Effect Controls shows
/// and edits keyframes over this whole span.
[[nodiscard]] inline std::pair<int64_t, int64_t>
clipVisibleLocalRange(const Track* track, const Clip& clip)
{
    int64_t first = 0;
    int64_t last = std::max<int64_t>(0, clip.duration());
    if (!track) return {first, last};
    const int64_t in = clip.timelineIn();
    for (size_t i = 0; i < track->transitionCount(); ++i) {
        const Transition* t = track->transition(i);
        // A one-sided fade sits inside its clip; only a two-clip transition
        // shows a clip beyond its own edges.
        if (!t || t->leftClipId == 0 || t->rightClipId == 0) continue;
        int64_t start = 0, end = 0;
        t->getRange(start, end);
        if (t->leftClipId == clip.id())  last  = std::max(last, end - in);
        if (t->rightClipId == clip.id()) first = std::min(first, start - in);
    }
    return {first, last};
}

} // namespace rt
