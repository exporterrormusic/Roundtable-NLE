/*
 * RenderComplexity.cpp — see RenderComplexity.h for the contract + heuristic.
 */

#include "timeline/RenderComplexity.h"

#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/Transition.h"

#include <algorithm>

namespace rt {

namespace {

constexpr int kHeavyLayerCount = 6;

struct Edge {
    int64_t tick;
    int layers;
    int effectsOrNests;
    int transitions;
};

struct Active {
    int layers{};
    int effectsOrNests{};
    int transitions{};

    RenderComplexity complexity() const
    {
        if (!layers) return RenderComplexity::Empty;
        if (effectsOrNests || layers >= kHeavyLayerCount || (transitions && layers >= 3))
            return RenderComplexity::NeedsRender;
        return RenderComplexity::RealTime;
    }
};

} // namespace

std::vector<RenderComplexitySegment> analyzeRenderComplexity(const Timeline& timeline)
{
    // Visit clips and effects once. Re-scanning the entire timeline at each
    // boundary made every render-bar refresh quadratic in the number of cuts.
    std::vector<Edge> edges;
    int64_t end = timeline.duration();
    const auto interval = [&](int64_t first, int64_t last, int layers, int heavy, int transitions) {
        end = std::max(end, last);
        first = std::max<int64_t>(first, 0);
        if (first >= last) return;
        edges.push_back({first, layers, heavy, transitions});
        edges.push_back({last, -layers, -heavy, -transitions});
    };
    for (size_t ti = 0; ti < timeline.trackCount(); ++ti) {
        const Track* tr = timeline.track(ti);
        if (!tr || tr->type() != TrackType::Video || tr->isDivider() || tr->isCaptionTrack())
            continue;
        for (size_t ci = 0; ci < tr->clipCount(); ++ci) {
            const Clip* clip = tr->clip(ci);
            if (!clip || !clip->isVisual()) continue;
            const bool heavy = clip->clipType() == ClipType::Sequence ||
                               clip->effects().hasActiveEffects();
            interval(clip->timelineIn(), clip->timelineOut(), 1, heavy, 0);
        }
        for (const Transition& transition : tr->transitions()) {
            int64_t first, last;
            transition.getRange(first, last);
            interval(first, last, 0, 0, 1);
        }
    }
    if (end <= 0) return {};

    std::sort(edges.begin(), edges.end(),
              [](const Edge& a, const Edge& b) { return a.tick < b.tick; });
    std::vector<RenderComplexitySegment> segments;
    Active active;
    int64_t start = 0;
    const auto appendUntil = [&](int64_t tick) {
        if (tick <= start) return;
        const auto cx = active.complexity();
        if (!segments.empty() && segments.back().complexity == cx)
            segments.back().endTick = tick;
        else
            segments.push_back({start, tick, cx});
        start = tick;
    };
    // Emit [start, edge) first. All coincident additions and removals are
    // applied before classifying the next non-empty half-open interval.
    for (const auto& edge : edges) {
        appendUntil(edge.tick);
        active.layers += edge.layers;
        active.effectsOrNests += edge.effectsOrNests;
        active.transitions += edge.transitions;
    }
    appendUntil(end);
    return segments;
}

} // namespace rt
