/*
 * Shared timeline audio rules for playback and offline rendering. All
 * time fields use timeline ticks (48 kHz), independent of source rate.
 */
#pragma once

#include "timeline/AudioClip.h"
#include "timeline/SequenceClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Transition.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace rt::timeline_audio {

inline void computePan(float pan, uint32_t channels, float& panL, float& panR)
{
    if (channels == 1) {
        const float theta = (pan + 1.0f) * 0.25f * 3.14159265f;
        panL = std::cos(theta);
        panR = std::sin(theta);
    } else {
        panL = std::min(1.0f, 1.0f - pan);
        panR = std::min(1.0f, 1.0f + pan);
    }
}

inline float clipPan(const Track& track, const AudioClip& clip)
{
    return std::clamp(track.pan() + clip.pan().evaluate(0), -1.0f, 1.0f);
}

struct TimelineAudioWindow {
    int64_t startFrame{0};
    int64_t endFrame{0};
};

struct TimelineAudioRegion {
    int64_t timelineStartFrame{0};
    int64_t timelineEndFrame{0};
    int64_t sourceStartFrame{0};
    int64_t sourceFrameCount{0};
};

// Compute how many ticks BEFORE this clip's natural start and AFTER its
// natural end we should pre-roll source samples so cross-dissolve
// transitions can actually crossfade (instead of fading down to silence
// then back up). Only true cross-dissolves — those with BOTH a left and
// a right clip — request extension; pure fade-in/fade-out transitions
// fit inside the clip's range already.
struct ClipTransitionExtension {
    int64_t beforeTicks{0};
    int64_t afterTicks{0};
};
inline ClipTransitionExtension computeClipTransitionExtension(const Track* track, uint64_t clipId)
{
    ClipTransitionExtension ext;
    if (!track) return ext;
    for (size_t i = 0; i < track->transitionCount(); ++i) {
        const Transition* t = track->transition(i);
        if (!t) continue;
        // Need both sides for a true crossfade — pure fades don't need handles.
        if (t->leftClipId == 0 || t->rightClipId == 0) continue;
        int64_t tStart, tEnd;
        t->getRange(tStart, tEnd);
        if (t->leftClipId == clipId) {
            const int64_t after = tEnd - t->editPointTick;
            if (after > ext.afterTicks) ext.afterTicks = after;
        }
        if (t->rightClipId == clipId) {
            const int64_t before = t->editPointTick - tStart;
            if (before > ext.beforeTicks) ext.beforeTicks = before;
        }
    }
    return ext;
}

inline std::optional<TimelineAudioRegion> computeTimelineAudioRegion(const AudioClip& clip,
                                                              const TimelineAudioWindow* window,
                                                              int64_t extendBeforeTicks = 0,
                                                              int64_t extendAfterTicks  = 0)
{
    const int64_t clipTimelineStart = clip.timelineIn();
    const int64_t clipTimelineEnd   = clipTimelineStart + clip.duration();

    // Expand the clip's playable timeline range to cover cross-dissolve
    // handles, then let the window/source-file edges clip back.
    int64_t regionTimelineStart = clipTimelineStart - extendBeforeTicks;
    int64_t regionTimelineEnd   = clipTimelineEnd   + extendAfterTicks;

    if (window) {
        regionTimelineStart = std::max(regionTimelineStart, window->startFrame);
        regionTimelineEnd   = std::min(regionTimelineEnd, window->endFrame);
        if (regionTimelineEnd <= regionTimelineStart) return std::nullopt;
    }

    const double absSpeed = std::max(0.000001, std::abs(clip.speed()));
    // clipTimelineOffset is NEGATIVE when the region pre-rolls before
    // the clip's natural start. The source frame can correspondingly
    // sit before sourceIn — clamp to file start if there's not enough
    // source handle, and shift regionTimelineStart to stay aligned.
    int64_t clipTimelineOffset  = regionTimelineStart - clipTimelineStart;
    int64_t sourceStartFrame = clip.sourceIn() + static_cast<int64_t>(std::floor(
        static_cast<double>(clipTimelineOffset) * absSpeed));
    if (sourceStartFrame < 0) {
        const int64_t deficitSrc = -sourceStartFrame;
        const int64_t shiftTicks = static_cast<int64_t>(std::ceil(
            static_cast<double>(deficitSrc) / absSpeed));
        regionTimelineStart += shiftTicks;
        clipTimelineOffset   = regionTimelineStart - clipTimelineStart;
        sourceStartFrame = clip.sourceIn() + static_cast<int64_t>(std::floor(
            static_cast<double>(clipTimelineOffset) * absSpeed));
        if (sourceStartFrame < 0) sourceStartFrame = 0;
        if (regionTimelineEnd <= regionTimelineStart) return std::nullopt;
    }
    const int64_t regionTimelineFrames = std::max<int64_t>(1, regionTimelineEnd - regionTimelineStart);
    const int64_t sourceFrameCount = std::max<int64_t>(1, static_cast<int64_t>(std::ceil(
        static_cast<double>(regionTimelineFrames) * absSpeed)));

    TimelineAudioRegion region;
    region.timelineStartFrame    = regionTimelineStart;
    region.timelineEndFrame      = regionTimelineEnd;
    region.sourceStartFrame      = sourceStartFrame;
    region.sourceFrameCount      = sourceFrameCount;
    return region;
}

// ── Nested-sequence audio expansion ─────────────────────────────────────────
//
// A SequenceClip on an audio track represents the inner sequence's mixed
// audio. The AudioEngine only understands AudioClips, so we recursively
// expand each SequenceClip into synthetic AudioClips mapped from the inner
// sequence's time space into the host (parent) time space, using the same
// in/out + offset math the video compositor uses for nested video.
//
// Synthetic clips get a deterministic id derived from the outer SequenceClip
// id and the inner clip id so their playback provider stays stable across
// reloads (no provider churn → no audio glitches).

constexpr int kMaxNestDepth = 4;

inline uint64_t mixNestId(uint64_t outer, uint64_t inner)
{
    // 64-bit splitmix-style hash so synthetic ids don't collide with real
    // clip ids or with each other across nesting levels.
    uint64_t x = outer * 0x9E3779B97F4A7C15ull;
    x ^= (inner + 0x165667B19E3779F9ull);
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27; x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x | 0x8000000000000000ull; // set high bit: clearly synthetic
}

// A false result means part of the audible graph could not be resolved.
// Preview can keep its other layers. Export must reject the incomplete plan.
template<class Resolve>
bool expandSequenceAudio(const SequenceClip& outerSeq,
                         const Timeline* hostTimeline,
                         const Resolve& resolve,
                         int depth,
                         std::vector<std::unique_ptr<AudioClip>>& out,
                         std::array<const Timeline*, kMaxNestDepth> ancestors = {},
                         std::optional<TimelineAudioWindow> visible = std::nullopt)
{
    int64_t from = outerSeq.timelineIn(), to = outerSeq.timelineOut();
    if (visible) {
        from = std::max(from, visible->startFrame);
        to = std::min(to, visible->endFrame);
    }
    if (from >= to) return true;
    if (depth >= kMaxNestDepth) return false;
    const Timeline* inner = resolve(outerSeq);
    if (!inner) return outerSeq.isOffline();
    ancestors[depth] = hostTimeline;
    for (int i = 0; i <= depth; ++i)
        if (inner == ancestors[i]) return false;

    bool complete = true;
    const int64_t T_o = outerSeq.timelineIn();
    const int64_t D_o = outerSeq.duration();
    const int64_t S_o = outerSeq.sourceIn();
    const int64_t innerSrcIn  = S_o;
    const int64_t innerSrcOut = S_o + D_o;
    const TimelineAudioWindow innerVisible{S_o + (from - T_o), S_o + (to - T_o)};

    // Map a clip living at [T_i, T_i+D_i) (inner-sequence time, source S_i)
    // into the outer host time space. Returns false if it falls entirely
    // outside the outer clip's visible window.
    auto mapToOuter = [&](const AudioClip& clip,
                          int64_t& outIn, int64_t& outDur, int64_t& outSrcIn) {
        const int64_t visStart = std::max(clip.timelineIn(), innerSrcIn);
        const int64_t visEnd   = std::min(clip.timelineOut(), innerSrcOut);
        if (visEnd <= visStart) return false;
        outIn    = T_o + (visStart - innerSrcIn);
        outDur   = visEnd - visStart;
        // Trimming a second of a 2x child skips two seconds of its media.
        outSrcIn = clip.sourceIn() + static_cast<int64_t>(std::floor(
            (visStart - clip.timelineIn()) * std::abs(clip.speed())));
        return true;
    };

    bool hasSolo = false;
    for (size_t ti = 0; ti < inner->trackCount(); ++ti) {
        const auto* track = inner->track(ti);
        if (track && track->type() == TrackType::Audio && track->isSoloed()) {
            hasSolo = true;
            break;
        }
    }
    for (size_t ti = 0; ti < inner->trackCount(); ++ti) {
        auto* trk = inner->track(ti);
        if (!trk || trk->type() != TrackType::Audio || trk->isMuted() ||
            trk->volume() == 0.0f || (hasSolo && !trk->isSoloed()))
            continue;

        for (size_t ci = 0; ci < trk->clipCount(); ++ci) {
            auto* c = trk->clip(ci);
            if (!c || !c->isEnabled()) continue;

            if (auto* ac = dynamic_cast<const AudioClip*>(c)) {
                int64_t nIn, nDur, nSrcIn;
                if (!mapToOuter(*ac, nIn, nDur, nSrcIn))
                    continue;
                auto cloneBase = ac->clone();
                auto* synth = dynamic_cast<AudioClip*>(cloneBase.get());
                if (!synth) continue;
                synth->setTimelineIn(nIn);
                synth->setDuration(nDur);
                synth->setSourceIn(nSrcIn);
                synth->setId(mixNestId(outerSeq.id(), ac->id()));

                // Bake inner-sequence audio crossfades. The parent track
                // has no transitions for this synthetic clip (its id is
                // synthetic), so the main loop's transition-envelope path
                // can't see the inner crossfade. Decompose each inner
                // transition the standard way: the clip on the left of the
                // transition fades OUT over the overlap, the clip on the
                // right fades IN over it. The main loop then turns these
                // fade durations into a playback gain envelope.
                for (size_t tri = 0; tri < trk->transitionCount(); ++tri) {
                    const Transition* tr = trk->transition(tri);
                    if (!tr) continue;
                    int64_t tS, tE;
                    tr->getRange(tS, tE);
                    const int64_t tDur = tE - tS;
                    if (tDur <= 0) continue;
                    if (tr->leftClipId == ac->id())
                        synth->setFadeOutDuration(
                            std::max<int64_t>(synth->fadeOutDuration(), tDur));
                    if (tr->rightClipId == ac->id())
                        synth->setFadeInDuration(
                            std::max<int64_t>(synth->fadeInDuration(), tDur));
                }

                out.push_back(std::unique_ptr<AudioClip>(
                    static_cast<AudioClip*>(cloneBase.release())));
            }
            else if (auto* sc = dynamic_cast<const SequenceClip*>(c)) {
                // Recurse: get the deeper sequence's synthetics in *inner*
                // time, then fold them through this outer clip's window.
                std::vector<std::unique_ptr<AudioClip>> deeper;
                if (!expandSequenceAudio(*sc, inner, resolve, depth + 1, deeper,
                                         ancestors, innerVisible))
                    complete = false;
                for (auto& d : deeper) {
                    int64_t nIn, nDur, nSrcIn;
                    if (!mapToOuter(*d, nIn, nDur, nSrcIn))
                        continue;
                    d->setTimelineIn(nIn);
                    d->setDuration(nDur);
                    d->setSourceIn(nSrcIn);
                    d->setId(mixNestId(outerSeq.id(), d->id()));
                    out.push_back(std::move(d));
                }
            }
        }
    }
    return complete;
}

} // namespace rt::timeline_audio
