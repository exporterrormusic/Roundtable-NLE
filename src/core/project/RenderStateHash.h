/*
 * RenderStateHash — hash of the compositing CONFIGURATION at a timeline tick.
 *
 * Foundation for the §4.6 slice-2 segment-render cache: the cache key for a
 * composited frame is (tick, tier, configHash).  The tick distinguishes
 * frames; the configHash makes a cached frame INVALIDATE the moment any edit
 * changes the state that produced it.  This file is that configHash.
 *
 * "Configuration" = everything that affects the composited pixels at a tick
 * EXCEPT the tick value itself, so identical configs across a clip's whole
 * span hash equal (the cache adds the tick separately).
 *
 * COMPLETENESS is the whole point: a missed field => a stale frame served
 * from cache after an edit.  We therefore hash the FULL serialized form of
 * every active clip (writeClip — the same routine that persists the project),
 * so no persisted field can be missed.  The cost is mild OVER-invalidation:
 * cosmetic fields (label, clip colour) also fold into the hash, so editing
 * them needlessly re-renders.  Over-invalidation is the SAFE direction
 * (wastes a re-render); under-invalidation (stale pixels) is the bug we must
 * never have.  For the same reason cross-track state (every track's mute/solo,
 * since soloing one track hides the others) and the sequence's pixel-affecting
 * Settings (resolution / fps / colour space) fold in globally.
 *
 * NESTED SEQUENCES: writeClip stores only the SequenceClip's reference, not the
 * referenced sequence's inner content — so an edit INSIDE a nested sequence
 * would not, on its own, change the parent's hash (→ stale cached frame).  When
 * a Project is supplied, hashCompositeConfigAt recurses into each active nested
 * sequence (mapping the outer tick through the clip's timelineIn + sourceIn,
 * exactly as the compositor does) and folds its inner config in.  Cycles and
 * runaway depth are guarded.  Pass the Project for correct nested invalidation;
 * omit it only for flat single-sequence timelines (e.g. unit tests).
 *
 * KNOWN COVERAGE GAPS — must be closed before the cache trusts this hash:
 *   - Global/app-level render prefs that bypass per-sequence Settings.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>

namespace rt {

class Timeline;
class Project;

class SequenceClip;

/// Both the compositor and its cache key must resolve the same child.
using SequenceLookup = std::function<const Timeline*(const SequenceClip&)>;

/// Folded into every hash. Bump to force every cached segment to re-render
/// after the hash algorithm or its coverage changes (old keys can never
/// collide with new ones; SegmentRenderCache deletes their files).
/// v2: nested-sequence inner config now folds in.
/// v4: transition offset and parameters (wipe softness) fold in.
/// v5: transition peers, loaded LUT content and watched source revisions.
inline constexpr uint32_t kRenderStateHashVersion = 5;

enum RenderStateFlag : uint32_t {
    RenderStateNone           = 0,
    RenderStatePreserveAlpha  = 1u << 0,
};

/// The media watcher supplies the same UTF-8 path -> (size, write time)
/// signatures it already obtains off-thread. Rendering never stats a path.
using RenderSourceSignatures =
    std::map<std::string, std::pair<std::uintmax_t, std::int64_t>>;
void publishRenderSourceSignatures(RenderSourceSignatures signatures);
void invalidateRenderSourceSignatures();

/// Reuse the previous config until the next clip or transition boundary.
/// Scope this object to ONE synchronous pass over an unchanged model, with
/// no event pumping. It must not survive a model edit, undo or rebind.
class RenderConfigProbe {
public:
    [[nodiscard]] uint64_t hashAt(const Timeline& timeline, int64_t tick,
                                  const Project* project = nullptr);
    [[nodiscard]] size_t evaluations() const noexcept { return m_evaluations; }

private:
    const Timeline* m_timeline{};
    const Project* m_project{};
    int64_t m_from{}, m_until{};
    uint64_t m_hash{}, m_revision{};
    size_t m_evaluations{};
};

/// 64-bit hash of the compositing configuration governing `tick`, including
/// the published source revisions. Supply `project`
/// so edits inside active NESTED sequences invalidate the parent's hash; pass
/// nullptr (the default) for a flat timeline with no nested sequences.
[[nodiscard]] uint64_t hashCompositeConfigAt(const Timeline& timeline, int64_t tick,
                                             const Project* project = nullptr,
                                             uint32_t renderFlags = RenderStateNone);

/// Same as above, resolving nested sequences through `sequences` instead of
/// a Project. Produces the identical hash for identical content.
[[nodiscard]] uint64_t hashCompositeConfigAt(const Timeline& timeline, int64_t tick,
                                             const SequenceLookup& sequences,
                                             uint32_t renderFlags = RenderStateNone);

/// Hash of a WHOLE sequence: settings, every track's flags and mix, every
/// clip's full serialized state (including its id) and every transition.
/// Two timelines hash equal exactly when a render snapshot of one would
/// render and cache like the other. Cost is one serialization pass, so
/// callers throttle it.
[[nodiscard]] uint64_t hashTimelineState(const Timeline& timeline);

} // namespace rt
