/*
 * test_render_state_hash.cpp — compositing-config hash (§4.6 slice 2a).
 *
 * hashCompositeConfigAt is the invalidation key for the future segment-render
 * cache, so the contract under test is exactly the safety property:
 *   - identical config (same active clips/state) hashes equal across ticks;
 *   - ANY pixel-affecting edit to an ACTIVE clip / track / settings changes
 *     the hash (no stale frames);
 *   - an edit to a clip NOT active at a tick leaves that tick's hash alone
 *     (so the cache isn't needlessly thrown away — the safe-but-not-wasteful
 *     direction).
 */

#include <gtest/gtest.h>

#include "project/RenderStateHash.h"
#include "project/Project.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Transition.h"
#include "timeline/SpineClip.h"
#include "timeline/SequenceClip.h"
#include "timeline/ImageClip.h"
#include "effects/Effect.h"
#include "effects/EffectStack.h"
#include "project/Settings.h"

namespace rt {
namespace {

TEST(RenderStateHash, OutputAlphaModeIsPartOfCacheIdentity)
{
    Timeline tl;
    tl.addVideoTrack("V1");
    EXPECT_NE(hashCompositeConfigAt(tl, 1000, nullptr, RenderStateNone),
              hashCompositeConfigAt(tl, 1000, nullptr, RenderStatePreserveAlpha));
}

Clip* addClip(Track* tr, int64_t in, int64_t dur)
{
    auto c = std::make_unique<SpineClip>();
    c->setTimelineIn(in);
    c->setDuration(dur);
    return tr->addClip(std::move(c));
}

TEST(RenderStateHash, StableWhenNothingChanges)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    addClip(v1, 0, 48000);
    EXPECT_EQ(hashCompositeConfigAt(tl, 1000), hashCompositeConfigAt(tl, 1000));
}

TEST(RenderStateHash, EqualAcrossTicksInSameConfig)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    addClip(v1, 0, 48000);
    // Two ticks governed by the same single clip — same config, same hash.
    EXPECT_EQ(hashCompositeConfigAt(tl, 1000), hashCompositeConfigAt(tl, 2000));
}

TEST(RenderStateHash, DiffersBetweenActiveClipAndGap)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    addClip(v1, 0, 48000);   // active at 1000, gap at 60000
    EXPECT_NE(hashCompositeConfigAt(tl, 1000), hashCompositeConfigAt(tl, 60000));
}

TEST(RenderStateHash, BlendModeChangeInvalidates)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    Clip* c = addClip(v1, 0, 48000);
    const uint64_t before = hashCompositeConfigAt(tl, 1000);
    c->setBlendMode(2);
    EXPECT_NE(before, hashCompositeConfigAt(tl, 1000));
}

TEST(RenderStateHash, ShutterAngleChangeInvalidates)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    Clip* c = addClip(v1, 0, 48000);
    const uint64_t before = hashCompositeConfigAt(tl, 1000);
    c->shutterAngle().setDefaultValue(180.0f);
    EXPECT_NE(before, hashCompositeConfigAt(tl, 1000));
}

TEST(RenderStateHash, AddingEffectInvalidates)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    Clip* c = addClip(v1, 0, 48000);
    const uint64_t before = hashCompositeConfigAt(tl, 1000);
    c->effects().addEffect(createEffect(EffectType::ColorCorrect));
    EXPECT_NE(before, hashCompositeConfigAt(tl, 1000));
}

TEST(RenderStateHash, MovingClipInvalidates)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    Clip* c = addClip(v1, 0, 48000);
    const uint64_t before = hashCompositeConfigAt(tl, 1000);
    c->setTimelineIn(500);   // shifted: tick 1000 now lands at a different source position
    EXPECT_NE(before, hashCompositeConfigAt(tl, 1000));
}

TEST(RenderStateHash, TransitionParametersInvalidate)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    Clip* left = addClip(v1, 0, 48000);
    Clip* right = addClip(v1, 48000, 48000);
    Transition t;
    t.duration = 12000;
    t.leftClipId = left->id();
    t.rightClipId = right->id();
    t.editPointTick = 48000;
    v1->addTransition(t);
    const int64_t tick = 48000;   // inside the transition
    const uint64_t base = hashCompositeConfigAt(tl, tick);

    Transition softer = t;
    softer.param1 = 0.5f;          // wipe softness
    v1->setTransition(0, softer);
    const uint64_t withSoftness = hashCompositeConfigAt(tl, tick);
    EXPECT_NE(base, withSoftness);

    Transition shifted = softer;
    shifted.offset = 1000;
    v1->setTransition(0, shifted);
    EXPECT_NE(withSoftness, hashCompositeConfigAt(tl, tick));
}

TEST(RenderStateHash, MutingTrackInvalidates)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    addClip(v1, 0, 48000);
    const uint64_t before = hashCompositeConfigAt(tl, 1000);
    v1->setMuted(true);
    EXPECT_NE(before, hashCompositeConfigAt(tl, 1000));
}

TEST(RenderStateHash, TransitionIncludesBothPeersBeyondTheirNaturalSpans)
{
    Timeline tl;
    auto* tr = tl.addVideoTrack("V1");
    auto* left = addClip(tr, 0, 48000);
    auto* right = addClip(tr, 48000, 48000);
    Transition t;
    t.duration = 12000;
    t.editPointTick = 48000;
    t.leftClipId = left->id();
    t.rightClipId = right->id();
    tr->addTransition(t);
    const auto before = hashCompositeConfigAt(tl, 41999);
    const auto incoming = hashCompositeConfigAt(tl, 42000);
    right->setBlendMode(2);
    EXPECT_EQ(before, hashCompositeConfigAt(tl, 41999));
    EXPECT_NE(incoming, hashCompositeConfigAt(tl, 42000));
    const auto after = hashCompositeConfigAt(tl, 54000);
    const auto outgoing = hashCompositeConfigAt(tl, 53999);
    left->setBlendMode(3);
    EXPECT_EQ(after, hashCompositeConfigAt(tl, 54000));
    EXPECT_NE(outgoing, hashCompositeConfigAt(tl, 53999));

    RenderConfigProbe probe;
    for (int64_t tick = -100; tick <= 96100; tick += 100)
        ASSERT_EQ(probe.hashAt(tl, tick), hashCompositeConfigAt(tl, tick)) << tick;
    EXPECT_LE(probe.evaluations(), 6u);
    EXPECT_EQ(probe.hashAt(tl, 0), hashCompositeConfigAt(tl, 0));
}

TEST(RenderStateHash, RevisionScanInvalidatesSamePathWithoutChangingSerializedModel)
{
    Timeline tl;
    auto* tr = tl.addVideoTrack("V1");
    auto picture = std::make_unique<ImageClip>("media/path.png");
    picture->setDuration(48000);
    tr->addClip(std::move(picture));
    const auto state = hashTimelineState(tl);
    RenderConfigProbe probe;
    publishRenderSourceSignatures({{"media/path.png", {160, 100}}});
    const auto oldHash = probe.hashAt(tl, 10);
    const auto gap = hashCompositeConfigAt(tl, 50000);
    invalidateRenderSourceSignatures();
    EXPECT_NE(probe.hashAt(tl, 10), oldHash);
    publishRenderSourceSignatures({{"media/path.png", {160, 101}}});
    EXPECT_NE(probe.hashAt(tl, 10), oldHash);
    EXPECT_EQ(probe.hashAt(tl, 10), hashCompositeConfigAt(tl, 10));
    EXPECT_EQ(hashTimelineState(tl), state);
    EXPECT_EQ(hashCompositeConfigAt(tl, 50000), gap);
    publishRenderSourceSignatures({{"media/path.png", {160, 100}}});
    EXPECT_EQ(probe.hashAt(tl, 10), oldHash);
    invalidateRenderSourceSignatures();
}

TEST(RenderStateHash, SoloingAnotherTrackInvalidates)
{
    // Cross-track: soloing V2 hides V1, so a tick where only V1 is active
    // must change hash even though V2 has no clip there.
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    auto* v2 = tl.addVideoTrack("V2");
    addClip(v1, 0, 48000);
    const uint64_t before = hashCompositeConfigAt(tl, 1000);
    v2->setSoloed(true);
    EXPECT_NE(before, hashCompositeConfigAt(tl, 1000));
}

TEST(RenderStateHash, SettingsChangeInvalidates)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    addClip(v1, 0, 48000);
    const uint64_t before = hashCompositeConfigAt(tl, 1000);
    tl.settings().setFrameRate(tl.settings().frameRate() + 1.0);
    EXPECT_NE(before, hashCompositeConfigAt(tl, 1000));

    const uint64_t mid = hashCompositeConfigAt(tl, 1000);
    tl.settings().setResolution(1280, 720);
    EXPECT_NE(mid, hashCompositeConfigAt(tl, 1000));
}

TEST(RenderStateHash, EditingInactiveClipDoesNotInvalidate)
{
    // A on [0,48000), B on [48000,96000) (same track, disjoint times).
    // Editing B must NOT change the hash at tick 1000 where only A is active.
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    addClip(v1, 0, 48000);
    Clip* b = addClip(v1, 48000, 48000);

    const uint64_t aOnly = hashCompositeConfigAt(tl, 1000);
    b->setBlendMode(3);
    EXPECT_EQ(aOnly, hashCompositeConfigAt(tl, 1000));   // unchanged — B inactive here
    // ...but B's own region DID change.
    // (sanity: the two regions hash differently regardless)
    EXPECT_NE(hashCompositeConfigAt(tl, 1000), hashCompositeConfigAt(tl, 60000));
}

// ── Nested-sequence coverage (§4.6 slice 2a gap closure) ────────────────────
//
// A SequenceClip serializes only its reference, so an edit INSIDE the nested
// sequence is invisible to writeClip.  hashCompositeConfigAt must recurse into
// the referenced sequence (given the Project) so such edits invalidate the
// parent's hash — otherwise the segment-render cache would serve stale frames.

namespace {

// Build a project whose parent sequence (index 0) nests the child (index 1)
// via a SequenceClip spanning [0, dur).  Outputs the SequenceClip, the child
// sequence's video track (for adding inner clips), and the first inner clip.
void setupNested(Project& proj, SequenceClip*& seqClipOut, Track*& childTrackOut,
                 Clip*& innerOut, int64_t dur = 48000)
{
    Timeline* parent = proj.sequence(0);
    Timeline* child  = proj.addSequence();          // index 1

    childTrackOut = child->addVideoTrack("V1");
    innerOut      = addClip(childTrackOut, 0, dur);  // inner clip

    auto* parentV1 = parent->addVideoTrack("V1");
    auto seq = std::make_unique<SequenceClip>();
    seq->setTimelineIn(0);
    seq->setDuration(dur);
    seq->setSequenceIndex(1);
    seqClipOut = static_cast<SequenceClip*>(parentV1->addClip(std::move(seq)));
}

} // namespace

TEST(RenderStateHash, NestedInnerEditInvalidatesParent)
{
    Project proj;
    SequenceClip* seqClip = nullptr;
    Track* childTrack = nullptr;
    Clip* inner = nullptr;
    setupNested(proj, seqClip, childTrack, inner);
    Timeline* parent = proj.sequence(0);

    const uint64_t before = hashCompositeConfigAt(*parent, 1000, &proj);

    // Edit a clip INSIDE the nested sequence.
    inner->setBlendMode(2);

    EXPECT_NE(before, hashCompositeConfigAt(*parent, 1000, &proj));
}

TEST(RenderStateHash, ProbeTracksNestedBoundariesAcrossEditsAndUndo)
{
    Project proj;
    SequenceClip* nest = nullptr;
    Track* childTrack = nullptr;
    Clip* inner = nullptr;
    setupNested(proj, nest, childTrack, inner);
    nest->setSourceIn(8000);
    for (int64_t duration : {24000, 36000, 24000}) {
        inner->setDuration(duration);
        RenderConfigProbe probe;
        for (int64_t tick = 0; tick < 48000; tick += 100) {
            ASSERT_EQ(probe.hashAt(*proj.sequence(0), tick, &proj),
                      hashCompositeConfigAt(*proj.sequence(0), tick, &proj)) << tick;
        }
        EXPECT_LE(probe.evaluations(), 2u);
    }
}

TEST(RenderStateHash, NestedEditInvisibleWithoutProject)
{
    // Proves the recursion (not some incidental field) is what catches the
    // inner edit: with no Project the parent hash can't see inside the nest.
    Project proj;
    SequenceClip* seqClip = nullptr;
    Track* childTrack = nullptr;
    Clip* inner = nullptr;
    setupNested(proj, seqClip, childTrack, inner);
    Timeline* parent = proj.sequence(0);

    const uint64_t before = hashCompositeConfigAt(*parent, 1000, /*project=*/nullptr);
    inner->setBlendMode(2);
    EXPECT_EQ(before, hashCompositeConfigAt(*parent, 1000, /*project=*/nullptr));
}

TEST(RenderStateHash, NestedSettingsChangeInvalidatesParent)
{
    // The nested sequence renders at ITS OWN resolution — changing it must
    // invalidate the parent composite.
    Project proj;
    SequenceClip* seqClip = nullptr;
    Track* childTrack = nullptr;
    Clip* inner = nullptr;
    setupNested(proj, seqClip, childTrack, inner);
    Timeline* parent = proj.sequence(0);
    Timeline* child  = proj.sequence(1);

    const uint64_t before = hashCompositeConfigAt(*parent, 1000, &proj);
    child->settings().setResolution(640, 480);
    EXPECT_NE(before, hashCompositeConfigAt(*parent, 1000, &proj));
}

TEST(RenderStateHash, NestedEditOutsideMappedTickDoesNotInvalidate)
{
    // The SequenceClip is trimmed (sourceIn) so the parent tick maps to a
    // specific inner region; editing an inner clip active only ELSEWHERE in
    // the child must not invalidate this parent tick (no needless re-render).
    Project proj;
    SequenceClip* seqClip = nullptr;
    Track* childTrack = nullptr;
    Clip* inner = nullptr;
    setupNested(proj, seqClip, childTrack, inner, /*dur=*/48000);

    // Second inner clip occupies a later inner region [48000, 96000).
    Clip* innerB = addClip(childTrack, 48000, 48000);
    Timeline* parent = proj.sequence(0);

    // Parent tick 1000 → innerTick 1000 (sourceIn 0), where only innerA lives.
    const uint64_t before = hashCompositeConfigAt(*parent, 1000, &proj);
    innerB->setBlendMode(3);                         // inactive at innerTick 1000
    EXPECT_EQ(before, hashCompositeConfigAt(*parent, 1000, &proj));
}

TEST(RenderStateHash, NestedSourceInRemapsInnerContent)
{
    // Sliding the nested clip's sourceIn changes which inner content shows,
    // so the parent hash at a fixed tick must change.
    Project proj;
    SequenceClip* seqClip = nullptr;
    Track* childTrack = nullptr;
    Clip* inner = nullptr;
    setupNested(proj, seqClip, childTrack, inner);
    Clip* innerB = addClip(childTrack, 48000, 48000);
    innerB->setBlendMode(3);                         // make region B distinguishable
    Timeline* parent = proj.sequence(0);

    const uint64_t before = hashCompositeConfigAt(*parent, 1000, &proj);
    seqClip->setSourceIn(48000);                     // now tick 1000 → innerTick 49000 (region B)
    EXPECT_NE(before, hashCompositeConfigAt(*parent, 1000, &proj));
}

TEST(RenderStateHash, SelfReferencingNestDoesNotInfiniteLoop)
{
    // A sequence that nests itself must be cycle-guarded, not recurse forever.
    Project proj;
    Timeline* parent = proj.sequence(0);
    auto* v1 = parent->addVideoTrack("V1");
    auto seq = std::make_unique<SequenceClip>();
    seq->setTimelineIn(0);
    seq->setDuration(48000);
    seq->setSequenceIndex(0);                        // references its own sequence
    v1->addClip(std::move(seq));

    // Must terminate (cycle guard) and be deterministic.
    const uint64_t h = hashCompositeConfigAt(*parent, 1000, &proj);
    EXPECT_EQ(h, hashCompositeConfigAt(*parent, 1000, &proj));
}

} // namespace
} // namespace rt
