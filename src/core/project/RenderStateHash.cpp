/*
 * RenderStateHash.cpp — see RenderStateHash.h for the contract + coverage.
 */

#include "project/RenderStateHash.h"

#include "project/schema/ClipSchemas.h" // clipBytes — full per-clip saved state
#include "project/BinaryIO.h"            // BinaryWriter
#include "project/Settings.h"
#include "project/Project.h"
#include "PathUtils.h"
#include "effects/LUT.h"
#include "timeline/ImageClip.h"
#include "timeline/PngPuppetClip.h"
#include "timeline/TierListClip.h"
#include "timeline/VideoClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/SequenceClip.h"
#include "timeline/Transition.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

namespace rt {

namespace {

// FNV-1a 64.  Cheap, dependency-free, good enough for a cache/invalidation
// key (not a security hash).
constexpr uint64_t kFnvOffset = 1469598103934665603ull;
constexpr uint64_t kFnvPrime  = 1099511628211ull;

// Bump to force every cached segment to re-render after the hash algorithm
// or its coverage changes (old keys can never collide with new ones).
// v2: nested-sequence inner config now folds in.
// v4: transition offset and parameters (wipe softness) fold in.
// v5: transition peers, loaded LUT content and watched source revisions.
constexpr uint32_t kHashVersion = 5;

// Until the watch scan completes, use a session-local revision for unknown
// files. An unresolved source cannot hit a persistent entry from a previous
// run. Only the UI thread publishes, render threads take one immutable copy.
struct SourceRevisions {
    RenderSourceSignatures signatures;
    uint64_t epoch{static_cast<uint64_t>(
        std::chrono::system_clock::now().time_since_epoch().count())};
    uint64_t revision{0};
};
std::atomic<std::shared_ptr<const SourceRevisions>> g_sources{
    std::make_shared<const SourceRevisions>()};

// Belt-and-braces ceiling on nested-sequence recursion; the explicit cycle
// guard (the ancestor stack) already prevents infinite loops, this just caps
// absurdly deep but acyclic nests.
constexpr int kMaxNestDepth = 16;

[[nodiscard]] uint64_t fnv1a(const uint8_t* data, size_t n)
{
    uint64_t h = kFnvOffset;
    for (size_t i = 0; i < n; ++i) {
        h ^= data[i];
        h *= kFnvPrime;
    }
    return h;
}

// Tracks that contribute pixels to the composite (video, incl. the pinned
// caption track which burns text in; dividers are visual separators only).
[[nodiscard]] bool isCompositingTrack(const Track& tr) noexcept
{
    return tr.type() == TrackType::Video && !tr.isDivider();
}

/// A clip's full saved state (the same bytes the project file holds).
void appendClipState(BinaryWriter& w, const Clip& clip)
{
    const std::vector<uint8_t> bytes = record::clipBytes(clip);
    w.writeU32(static_cast<uint32_t>(bytes.size()));
    w.writeBytes(bytes.data(), bytes.size());
}

void appendDependencies(BinaryWriter& w, const Clip& clip, const SourceRevisions& sources)
{
    const auto addPath = [&](const std::string& path) {
        if (path.empty()) return;
        auto it = sources.signatures.find(path);
        if (it == sources.signatures.end() && !sources.signatures.empty() &&
            (path.find('\\') != std::string::npos || path.find("./") != std::string::npos)) {
            const auto normalized = utf8ToPath(path).lexically_normal().generic_u8string();
            it = sources.signatures.find(std::string(
                reinterpret_cast<const char*>(normalized.data()), normalized.size()));
        }
        if (it == sources.signatures.end()) {
            w.writeU8(0x21);
            w.writeU64(sources.epoch);
        } else {
            w.writeU8(0x22);
            w.writeU64(it->second.first);
            w.writeI64(it->second.second);
        }
    };
    if (const auto* video = dynamic_cast<const VideoClip*>(&clip)) {
        addPath(video->mediaPath());
        addPath(video->videoMutePath());
        addPath(video->videoTalkPath());
    } else if (const auto* image = dynamic_cast<const ImageClip*>(&clip)) {
        addPath(image->mediaPath());
    } else if (const auto* tier = dynamic_cast<const TierListClip*>(&clip)) {
        for (const auto& entry : tier->entries()) addPath(entry.imagePath);
    } else if (const auto* puppet = dynamic_cast<const PngPuppetClip*>(&clip)) {
        for (const auto& path : puppet->facePaths()) addPath(path);
    }
    const auto& stack = clip.effects();
    for (size_t i = 0; i < stack.effectCount(); ++i) {
        const auto* lut = dynamic_cast<const LUT*>(&stack.effect(i));
        if (!lut) continue;
        const auto cube = lut->cube();
        w.writeU8(0x23);
        w.writeU32(cube ? cube->size : 0);
        if (cube) {
            const auto* data = reinterpret_cast<const uint8_t*>(cube->data.data());
            w.writeU64(cube->contentHash ? cube->contentHash
                : fnv1a(data, cube->data.size() * sizeof(float)));
        }
    }
}

// Append the full compositing config governing `tick` of `timeline` into `w`.
// Recurses into active nested sequences when `sequences` is supplied; `ancestors`
// is the stack of timelines already being hashed up the recursion, used to break
// reference cycles (a sequence that nests itself, directly or transitively).
void appendCompositeConfig(BinaryWriter& w, const Timeline& timeline, int64_t tick,
                           const SequenceLookup* sequences, int depth,
                           std::vector<const Timeline*>& ancestors,
                           const SourceRevisions& sources, int64_t* nextChange)
{
    const auto boundary = [&](int64_t at) {
        if (nextChange && at > tick && at < *nextChange) *nextChange = at;
    };
    // ── Sequence settings that affect pixels ────────────────────────────
    const Settings& s = timeline.settings();
    w.writeU32(s.resolution().width);
    w.writeU32(s.resolution().height);
    w.writeF64(s.frameRate());
    w.writeU8(static_cast<uint8_t>(s.colorSpace()));

    // ── Cross-track mute/solo (soloing one track hides the others, so this
    //    affects EVERY tick's composite even for tracks not active here) ──
    for (size_t ti = 0; ti < timeline.trackCount(); ++ti) {
        const Track* tr = timeline.track(ti);
        if (!tr || !isCompositingTrack(*tr)) continue;
        w.writeU8(0x10);
        w.writeU32(static_cast<uint32_t>(ti));
        w.writeU8(tr->isMuted()  ? 1 : 0);
        w.writeU8(tr->isSoloed() ? 1 : 0);
    }

    // ── Active layers + transitions, in compositing (track) order ───────
    for (size_t ti = 0; ti < timeline.trackCount(); ++ti) {
        const Track* tr = timeline.track(ti);
        if (!tr || !isCompositingTrack(*tr)) continue;

        // The compositor renders both sides throughout a transition, even
        // before the incoming clip starts or after the outgoing clip ends.
        std::vector<uint64_t> peers;
        for (const auto& t : tr->transitions()) {
            int64_t start, end;
            t.getRange(start, end);
            boundary(start);
            boundary(end);
            if (tick < start || tick >= end) continue;
            if (t.leftClipId) peers.push_back(t.leftClipId);
            if (t.rightClipId) peers.push_back(t.rightClipId);
        }
        for (size_t ci = 0; ci < tr->clipCount(); ++ci) {
            const Clip* c = tr->clip(ci);
            if (!c) continue;
            boundary(c->timelineIn());
            boundary(c->timelineOut());
            if ((tick < c->timelineIn() || tick >= c->timelineOut()) &&
                std::find(peers.begin(), peers.end(), c->id()) == peers.end()) continue;
            w.writeU8(0x01);                              // active-clip marker
            w.writeU32(static_cast<uint32_t>(ti));        // its track (layer order)
            appendClipState(w, *c);                       // FULL saved state

            appendDependencies(w, *c, sources);
            // Nested sequence: the clip state holds only the reference, so fold
            // in the referenced sequence's inner config at the mapped tick —
            // otherwise an edit inside the nested sequence wouldn't invalidate
            // this composite.  Map the outer tick exactly as the compositor:
            // localTick = tick - timelineIn, innerTick = localTick + sourceIn
            // (see CompositeServiceLayerBuildNested::buildSequenceClipFrame).
            if (sequences && *sequences && c->clipType() == ClipType::Sequence
                    && depth < kMaxNestDepth) {
                const auto* seqClip = static_cast<const SequenceClip*>(c);
                const Timeline* inner = (*sequences)(*seqClip);
                // Cycle guard: skip if `inner` is already on the ancestor stack
                // (including the timeline we're currently hashing).
                bool onStack = (inner == &timeline);
                for (const Timeline* a : ancestors)
                    if (a == inner) { onStack = true; break; }
                if (inner && !onStack) {
                    int64_t innerTick = (tick - c->timelineIn()) + c->sourceIn();
                    if (innerTick < 0) innerTick = 0;
                    w.writeU8(0x03);                      // nested-config marker
                    ancestors.push_back(&timeline);
                    int64_t innerEnd = INT64_MAX;
                    appendCompositeConfig(w, *inner, innerTick, sequences, depth + 1,
                                          ancestors, sources, nextChange ? &innerEnd : nullptr);
                    if (nextChange && innerEnd != INT64_MAX) {
                        // When a transition clamps a negative inner tick to
                        // zero, this errs on the side of an earlier recheck.
                        const int64_t delta = innerEnd - innerTick;
                        if (tick <= INT64_MAX - delta) boundary(tick + delta);
                    }
                    ancestors.pop_back();
                }
            }
        }

        for (const Transition& t : tr->transitions()) {
            int64_t ts = 0, te = 0;
            t.getRange(ts, te);
            if (tick < ts || tick >= te) continue;
            w.writeU8(0x02);                              // active-transition marker
            w.writeU8(static_cast<uint8_t>(t.type));
            w.writeI64(t.duration);
            w.writeI64(t.offset);
            w.writeI64(t.editPointTick);
            w.writeU64(t.leftClipId);
            w.writeU64(t.rightClipId);
            w.writeF32(t.param1);                         // e.g. wipe softness
            w.writeF32(t.param2);
        }
    }
}

uint64_t configHash(const Timeline& timeline, int64_t tick, const SequenceLookup& sequences,
                    uint32_t flags, const SourceRevisions& sources, int64_t* nextChange)
{
    BinaryWriter w;
    w.writeU32(kHashVersion);
    w.writeU32(flags);
    std::vector<const Timeline*> ancestors;
    appendCompositeConfig(w, timeline, tick, &sequences, 0, ancestors, sources, nextChange);
    return fnv1a(w.data().data(), w.data().size());
}

} // namespace

void publishRenderSourceSignatures(RenderSourceSignatures signatures)
{
    const auto previous = g_sources.load();
    auto sources = std::make_shared<SourceRevisions>();
    sources->signatures = std::move(signatures);
    sources->epoch = previous->epoch;
    sources->revision = previous->revision + 1;
    g_sources.store(std::move(sources));
}

void invalidateRenderSourceSignatures()
{
    const auto previous = g_sources.load();
    auto sources = std::make_shared<SourceRevisions>();
    sources->epoch = previous->epoch + 1;
    sources->revision = previous->revision + 1;
    g_sources.store(std::move(sources));
}

uint64_t RenderConfigProbe::hashAt(const Timeline& timeline, int64_t tick, const Project* project)
{
    const auto sources = g_sources.load();
    if (m_timeline == &timeline && m_project == project && tick >= m_from &&
        tick < m_until && m_revision == sources->revision) return m_hash;
    SequenceLookup lookup;
    if (project) lookup = [project](const SequenceClip& clip) -> const Timeline* {
        return project->sequence(project->resolveSequenceIndex(clip));
    };
    int64_t until = INT64_MAX;
    const auto hash = configHash(timeline, tick, lookup, RenderStateNone, *sources, &until);
    m_timeline = &timeline;
    m_project = project;
    m_from = tick;
    m_until = until;
    m_revision = sources->revision;
    ++m_evaluations;
    return m_hash = hash;
}

uint64_t hashCompositeConfigAt(const Timeline& timeline, int64_t tick,
                               const Project* project, uint32_t renderFlags)
{
    if (!project)
        return hashCompositeConfigAt(timeline, tick, SequenceLookup{}, renderFlags);
    const SequenceLookup lookup = [project](const SequenceClip& clip) -> const Timeline* {
        return project->sequence(project->resolveSequenceIndex(clip));
    };
    return hashCompositeConfigAt(timeline, tick, lookup, renderFlags);
}

uint64_t hashCompositeConfigAt(const Timeline& timeline, int64_t tick,
                               const SequenceLookup& sequences, uint32_t renderFlags)
{
    return configHash(timeline, tick, sequences, renderFlags, *g_sources.load(), nullptr);
}

uint64_t hashTimelineState(const Timeline& timeline)
{
    BinaryWriter w;
    const Settings& s = timeline.settings();
    w.writeU32(s.resolution().width);
    w.writeU32(s.resolution().height);
    w.writeF64(s.frameRate());
    w.writeU8(static_cast<uint8_t>(s.colorSpace()));

    for (size_t ti = 0; ti < timeline.trackCount(); ++ti) {
        const Track* tr = timeline.track(ti);
        if (!tr) continue;
        w.writeU8(0x10);
        w.writeU8(static_cast<uint8_t>(tr->type()));
        w.writeU8(static_cast<uint8_t>((tr->isMuted() ? 1 : 0)
                                     | (tr->isSoloed() ? 2 : 0)
                                     | (tr->isDivider() ? 4 : 0)
                                     | (tr->isCaptionTrack() ? 8 : 0)
                                     | (tr->isPermanentDivider() ? 16 : 0)));
        w.writeF32(tr->volume());
        w.writeF32(tr->pan());
        for (size_t ci = 0; ci < tr->clipCount(); ++ci) {
            const Clip* c = tr->clip(ci);
            if (!c) continue;
            w.writeU8(0x01);
            appendClipState(w, *c);
        }
        for (const Transition& t : tr->transitions()) {
            w.writeU8(0x02);
            w.writeU8(static_cast<uint8_t>(t.type));
            w.writeI64(t.duration);
            w.writeI64(t.offset);
            w.writeI64(t.editPointTick);
            w.writeU64(t.leftClipId);
            w.writeU64(t.rightClipId);
            w.writeF32(t.param1);
            w.writeF32(t.param2);
        }
    }
    return fnv1a(w.data().data(), w.data().size());
}

} // namespace rt
