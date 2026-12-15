/*
 * ROUNDTABLE NLE v2 — Project & Serialization unit tests
 * Step 5: Project file I/O validation
 *
 * Tests: Settings, Project factory, AssetDatabase, ProjectSerializer
 *        round-trip and file I/O.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <set>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#endif

#include "AppPaths.h"
#include "project/Project.h"
#include "project/Settings.h"
#include "project/AssetDatabase.h"
#include "project/ProjectSerializer.h"
#include "project/ProjectSaveState.h"
#include "project/BinaryIO.h"
#include "project/schema/RecordIO.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/SpineClip.h"
#include "timeline/VideoClip.h"
#include "timeline/AudioClip.h"
#include "timeline/TitleClip.h"
#include "timeline/AdjustmentClip.h"
#include "timeline/ImageClip.h"
#include "timeline/SequenceClip.h"
#include "timeline/CaptionClip.h"
#include "timeline/PngPuppetClip.h"
#include "timeline/GraphicClip.h"
#include "timeline/GraphicLayer.h"
#include "timeline/OpacityMask.h"
#include "effects/EffectStack.h"
#include "effects/ColorCorrect.h"
#include "effects/Blur.h"
#include "effects/ColorGrading.h"
#include "timeline/Marker.h"
#include "timeline/Transition.h"
#include "timeline/KeyframeTrack.h"
#include "command/CommandStack.h"
#include "command/CompoundCommand.h"
#include "command/LambdaCommand.h"
#include "edit/EditSession.h"
#include "audiofx/Distortion.h"
#include "audiofx/Delay.h"
#include "audiofx/Reverb.h"
#include "audiofx/EssentialSound.h"
#include "audiofx/FxChain.h"
#include "audiofx/ParametricEQ.h"
#include "audiofx/Dynamics.h"
#include "support/LegacyProjectWriterV47.h"

using namespace rt;

namespace {

uint32_t readLe32(const std::vector<uint8_t>& data, size_t offset)
{
    if (offset > data.size() || data.size() - offset < 4) return 0;
    return static_cast<uint32_t>(data[offset])
         | (static_cast<uint32_t>(data[offset + 1]) << 8)
         | (static_cast<uint32_t>(data[offset + 2]) << 16)
         | (static_cast<uint32_t>(data[offset + 3]) << 24);
}

void writeLe32(std::vector<uint8_t>& data, size_t offset, uint32_t value)
{
    ASSERT_LE(offset + 4, data.size());
    data[offset]     = static_cast<uint8_t>(value);
    data[offset + 1] = static_cast<uint8_t>(value >> 8);
    data[offset + 2] = static_cast<uint8_t>(value >> 16);
    data[offset + 3] = static_cast<uint8_t>(value >> 24);
}

size_t findSectionPayload(const std::vector<uint8_t>& data, uint32_t wantedTag)
{
    if (data.size() < 32) return std::string::npos;
    const uint32_t count = readLe32(data, 12);
    size_t pos = 32;
    for (uint32_t i = 0; i < count; ++i) {
        if (pos > data.size() || data.size() - pos < 8)
            return std::string::npos;
        const uint32_t tag = readLe32(data, pos);
        const uint32_t size = readLe32(data, pos + 4);
        pos += 8;
        if (size > data.size() - pos)
            return std::string::npos;
        if (tag == wantedTag)
            return pos;
        pos += size;
    }
    return std::string::npos;
}

bool removeSection(std::vector<uint8_t>& data, uint32_t wantedTag)
{
    if (data.size() < 32) return false;
    const uint32_t count = readLe32(data, 12);
    size_t pos = 32;
    for (uint32_t i = 0; i < count; ++i) {
        if (pos > data.size() || data.size() - pos < 8) return false;
        const uint32_t tag = readLe32(data, pos);
        const uint32_t size = readLe32(data, pos + 4);
        if (size > data.size() - pos - 8) return false;
        if (tag == wantedTag) {
            data.erase(data.begin() + static_cast<ptrdiff_t>(pos),
                       data.begin() + static_cast<ptrdiff_t>(pos + 8 + size));
            writeLe32(data, 12, count - 1);
            return true;
        }
        pos += 8 + size;
    }
    return false;
}

} // namespace

// ═══════════════════════════════════════════════════════════════════════════
// Settings tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(SettingsTest, DefaultValues)
{
    Settings s;
    EXPECT_EQ(s.resolution().width, 1920u);
    EXPECT_EQ(s.resolution().height, 1080u);
    EXPECT_DOUBLE_EQ(s.frameRate(), 30.0);
    EXPECT_EQ(s.colorSpace(), ColorSpace::sRGB);
    EXPECT_EQ(s.sampleRate(), 48000u);
    EXPECT_EQ(s.audioBitDepth(), 16u);
    EXPECT_EQ(s.audioChannels(), 2u);
    EXPECT_EQ(s.exportSettings().codec, "h264_nvenc");
    EXPECT_EQ(s.exportSettings().quality, 23u);
}

TEST(SettingsTest, Setters)
{
    Settings s;
    s.setResolution(3840, 2160);
    EXPECT_EQ(s.resolution().width, 3840u);
    EXPECT_EQ(s.resolution().height, 2160u);

    s.setFrameRate(60.0);
    EXPECT_DOUBLE_EQ(s.frameRate(), 60.0);

    s.setColorSpace(ColorSpace::Rec709);
    EXPECT_EQ(s.colorSpace(), ColorSpace::Rec709);

    AudioFormat af{96000, 24, 6};
    s.setAudioFormat(af);
    EXPECT_EQ(s.sampleRate(), 96000u);
    EXPECT_EQ(s.audioBitDepth(), 24u);
    EXPECT_EQ(s.audioChannels(), 6u);
}

TEST(SettingsTest, TicksPerFrame)
{
    Settings s;
    s.setFrameRate(30.0);
    EXPECT_EQ(s.ticksPerFrame(), 1600); // 48000 / 30

    s.setFrameRate(24.0);
    EXPECT_EQ(s.ticksPerFrame(), 2000); // 48000 / 24

    // NTSC: the nominal (rounded) length, not a truncated 1601.
    s.setFrameRate(29.97);
    EXPECT_EQ(s.ticksPerFrame(), 1602);
    EXPECT_EQ(s.frameGrid().numerator, 30000u);
    EXPECT_EQ(s.frameGrid().denominator, 1001u);
}

TEST(SettingsTest, Equality)
{
    Settings a, b;
    EXPECT_EQ(a, b);

    b.setFrameRate(60.0);
    EXPECT_NE(a, b);

    a.setFrameRate(60.0);
    EXPECT_EQ(a, b);
}

// ═══════════════════════════════════════════════════════════════════════════
// Project tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(ProjectTest, Construction)
{
    Project p;
    EXPECT_EQ(p.name(), "Untitled");
    EXPECT_FALSE(p.isModified());
    EXPECT_NE(p.timeline(), nullptr);
    EXPECT_NE(p.assets(), nullptr);
    EXPECT_NE(p.commandStack(), nullptr);
    EXPECT_EQ(p.formatVersion(), 2u);
}

TEST(ProjectTest, CreateNewFactory)
{
    auto p = Project::createNew("Test Project");
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->name(), "Test Project");
    EXPECT_FALSE(p->isModified());

    // Should have default tracks: Video 1 + Audio 1
    EXPECT_EQ(p->timeline()->trackCount(), 2u);
    EXPECT_EQ(p->timeline()->track(0)->type(), TrackType::Video);
    EXPECT_EQ(p->timeline()->track(1)->type(), TrackType::Audio);
    EXPECT_EQ(p->timeline()->track(0)->name(), "Video 1");
    EXPECT_EQ(p->timeline()->track(1)->name(), "Audio 1");
}

TEST(ProjectTest, ModifiedFlag)
{
    Project p;
    EXPECT_FALSE(p.isModified());
    p.setModified(true);
    EXPECT_TRUE(p.isModified());
    p.setModified(false);
    EXPECT_FALSE(p.isModified());
}

TEST(ProjectTest, MovesKeepAudioStoreBlobAndDirtyObserverBoundToNewOwner)
{
    Project original;
    auto* stack = original.commandStack();
    EXPECT_EQ(original.audioSessions(), nullptr);
    // Use an aliasing control block so core tests can check ownership
    // without defining or constructing the UI's AudioSessionStore.
    auto lifetime = std::make_shared<int>(1);
    original.setAudioSessions(std::shared_ptr<AudioSessionStore>(lifetime, nullptr));
    const std::vector<uint8_t> bytes{8, 0, 0, 0, 42};
    original.setAudioSyncBlob(bytes);
    int refreshes = 0;
    stack->setChangeCallback([&] { ++refreshes; });
    stack->execute(std::make_unique<LambdaCommand>("Project edit", [] {}, [] {}));
    EXPECT_TRUE(original.isModified());
    original.setModified(false);

    Project moved(std::move(original));
    EXPECT_EQ(moved.commandStack(), stack);
    EXPECT_EQ(original.audioSessions().use_count(), 0);
    EXPECT_FALSE(moved.audioSessions().owner_before(lifetime));
    EXPECT_FALSE(lifetime.owner_before(moved.audioSessions()));
    EXPECT_EQ(moved.audioSyncBlob(), bytes);
    ASSERT_TRUE(stack->undo());
    EXPECT_TRUE(moved.isModified());
    EXPECT_FALSE(original.isModified());
    moved.setModified(false);

    Project assigned;
    assigned.setAudioSyncBlob({99});
    assigned = std::move(moved);
    EXPECT_EQ(assigned.commandStack(), stack);
    EXPECT_EQ(moved.audioSessions().use_count(), 0);
    EXPECT_FALSE(assigned.audioSessions().owner_before(lifetime));
    EXPECT_FALSE(lifetime.owner_before(assigned.audioSessions()));
    EXPECT_EQ(assigned.audioSyncBlob(), bytes);
    ASSERT_TRUE(stack->redo());
    EXPECT_TRUE(assigned.isModified());
    EXPECT_FALSE(moved.isModified());
    EXPECT_FALSE(original.isModified());
    EXPECT_EQ(refreshes, 3);
    assigned.setAudioSessions(nullptr);
    EXPECT_EQ(lifetime.use_count(), 1);
}

TEST(ProjectTest, AudioSessionHistoryDoesNotMarkProjectEdits)
{
    Project project;
    auto* stack = project.commandStack();
    std::vector<bool> refreshes;
    std::vector<bool> events;
    stack->setChangeCallback([&] { refreshes.push_back(stack->audioSessionChange()); });
    stack->addHistoryListener([&](CommandStack::HistoryEvent) {
        events.push_back(stack->audioSessionChange());
    });

    // A bin-only edit skips timeline refresh but belongs to the project.
    stack->execute(std::make_unique<LambdaCommand>("Bin", [] {}, [] {}, false));
    EXPECT_TRUE(project.isModified());
    project.setModified(false);
    int edits = 0;
    auto audioEdit = [&] {
        return std::make_unique<AudioSessionCommand>("Audio", [&] { ++edits; }, [&] { --edits; });
    };
    stack->execute(audioEdit());
    EXPECT_EQ(edits, 1);
    EXPECT_FALSE(stack->undoAffectsTimeline());
    ++edits; // live edit already applied
    stack->pushWithoutExecute(audioEdit());
    EXPECT_EQ(edits, 2);
    ASSERT_TRUE(stack->jumpToIndex(1)); // undo both, exposing a bin edit
    EXPECT_EQ(edits, 0);
    EXPECT_FALSE(stack->redoAffectsTimeline());
    ASSERT_TRUE(stack->jumpToIndex(3));
    EXPECT_EQ(edits, 2);
    EXPECT_FALSE(project.isModified());
    EXPECT_FALSE(stack->audioSessionChange());
    stack->clear();
    EXPECT_FALSE(project.isModified());
    EXPECT_EQ(events, (std::vector<bool>{false, true, true, true, true, true, true, false}));
    EXPECT_EQ(refreshes, events);
}

TEST(ProjectTest, AudioOnlyGroupsAndMixedGroupsHaveDifferentDirtyScopes)
{
    Project project;
    auto* stack = project.commandStack();
    auto audio = [] { return std::make_unique<AudioSessionCommand>("Audio", [] {}, [] {}); };
    stack->beginMacro("Audio macro");
    stack->execute(audio());
    stack->pushWithoutExecute(audio());
    stack->endMacro();
    EXPECT_FALSE(stack->undoAffectsTimeline());
    ASSERT_TRUE(stack->undo());
    ASSERT_TRUE(stack->redo());
    auto compound = std::make_unique<CompoundCommand>("Audio compound");
    compound->addCommand(audio());
    compound->addExecuted(audio());
    stack->execute(std::move(compound));
    EXPECT_FALSE(project.isModified());
    stack->beginMacro("Mixed");
    stack->execute(audio());
    stack->execute(std::make_unique<LambdaCommand>("Timeline", [] {}, [] {}));
    stack->endMacro();
    EXPECT_TRUE(stack->undoAffectsTimeline());
    EXPECT_TRUE(project.isModified());
    project.setModified(false);
    ASSERT_TRUE(stack->undo());
    EXPECT_TRUE(project.isModified());
    project.setModified(false);
    ASSERT_TRUE(stack->redo());
    EXPECT_TRUE(project.isModified());
}

TEST(ProjectTest, AudioNotificationSurvivesNestedChangeAndOpenTimelineGesture)
{
    Project project;
    auto* stack = project.commandStack();
    EditSession edits(*stack);
    ASSERT_TRUE(edits.beginGesture("Drag", *project.timeline()));
    stack->execute(std::make_unique<AudioSessionCommand>("Audio", [] {}, [] {}));
    EXPECT_FALSE(edits.commit());
    EXPECT_EQ(stack->undoCount(), 1u);
    EXPECT_FALSE(project.isModified());
    ASSERT_TRUE(stack->undo());

    std::vector<bool> events;
    stack->setChangeCallback([&] {
        if (stack->audioSessionChange())
            stack->execute(std::make_unique<LambdaCommand>("Nested", [] {}, [] {}));
    });
    stack->addHistoryListener([&](CommandStack::HistoryEvent) {
        events.push_back(stack->audioSessionChange());
    });
    ASSERT_TRUE(stack->redo());
    EXPECT_EQ(events, (std::vector<bool>{false, true}));
    EXPECT_TRUE(project.isModified());
    EXPECT_FALSE(stack->audioSessionChange());
}

TEST(ProjectTest, NameAndPath)
{
    Project p;
    p.setName("My Project");
    EXPECT_EQ(p.name(), "My Project");

    p.setFilePath("C:/test/project.rtp");
    EXPECT_EQ(p.filePath(), std::filesystem::path("C:/test/project.rtp"));
}

// ═══════════════════════════════════════════════════════════════════════════
// AssetDatabase tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(AssetDatabaseTest, AddAndFind)
{
    AssetDatabase db;
    EXPECT_EQ(db.assetCount(), 0u);

    AssetEntry e;
    e.type = AssetType::Audio;
    e.name = "test.wav";
    e.path = "audio/test.wav";
    uint64_t id = db.addAsset(std::move(e));

    EXPECT_EQ(db.assetCount(), 1u);
    EXPECT_GT(id, 0u);

    const AssetEntry* found = db.findById(id);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->name, "test.wav");
    EXPECT_EQ(found->type, AssetType::Audio);
}

TEST(AssetDatabaseTest, FindByType)
{
    AssetDatabase db;

    AssetEntry a1; a1.type = AssetType::Audio; a1.name = "a1.wav";
    AssetEntry a2; a2.type = AssetType::Audio; a2.name = "a2.wav";
    AssetEntry v1; v1.type = AssetType::Video; v1.name = "v1.mp4";
    db.addAsset(std::move(a1));
    db.addAsset(std::move(a2));
    db.addAsset(std::move(v1));

    auto audios = db.findByType(AssetType::Audio);
    EXPECT_EQ(audios.size(), 2u);

    auto videos = db.findByType(AssetType::Video);
    EXPECT_EQ(videos.size(), 1u);

    auto images = db.findByType(AssetType::Image);
    EXPECT_EQ(images.size(), 0u);
}

TEST(AssetDatabaseTest, Remove)
{
    AssetDatabase db;
    AssetEntry e; e.type = AssetType::Image; e.name = "bg.png";
    uint64_t id = db.addAsset(std::move(e));
    EXPECT_EQ(db.assetCount(), 1u);

    db.removeAsset(id);
    EXPECT_EQ(db.assetCount(), 0u);
    EXPECT_EQ(db.findById(id), nullptr);
}

TEST(AssetDatabaseTest, RemoveNonExistent)
{
    AssetDatabase db;
    // Should not crash
    db.removeAsset(999);
    EXPECT_EQ(db.assetCount(), 0u);
}

// ═══════════════════════════════════════════════════════════════════════════
// ProjectSerializer tests
// ═══════════════════════════════════════════════════════════════════════════

class SerializerTest : public ::testing::Test
{
protected:
    ProjectSerializer serializer;

    /// Build a project with various data for round-trip testing
    std::unique_ptr<Project> makeTestProject()
    {
        auto p = Project::createNew("Serializer Test");
        auto* tl = p->timeline();

        // Modify settings
        p->settings().setResolution(3840, 2160);
        p->settings().setFrameRate(60.0);
        p->settings().setColorSpace(ColorSpace::Rec709);

        AudioFormat af{96000, 24, 2};
        p->settings().setAudioFormat(af);

        ExportSettings es;
        es.codec = "hevc_nvenc";
        es.quality = 18;
        es.audioBitrate = 320;
        es.outputPath = "C:/output/video.mp4";
        p->settings().setExportSettings(es);

        tl->setName("Main Sequence");
        tl->setPlayheadPosition(48000);
        tl->setInPoint(0);
        tl->setOutPoint(480000);

        // Add a SpineClip to Video 1
        auto spine = std::make_unique<SpineClip>();
        spine->setCharacterName("Modernia");
        spine->setOutfit("outfit_01");
        spine->setStance(CharacterStance::Aim);
        spine->setAnimationName("talk_01");
        spine->setLooping(false);
        spine->setTalking(true);
        spine->setAnimationSpeed(1.5f);
        spine->setCrop(0.1f, 0.2f, 0.0f, 0.05f);
        spine->setTimelineIn(0);
        spine->setDuration(96000);
        spine->setLabel("Modernia Talk");
        spine->setColor(0xFFFF0000);
        tl->track(0)->addClip(std::move(spine));

        // Add a VideoClip
        auto video = std::make_unique<VideoClip>();
        video->setMediaPath("videos/intro.mp4");
        video->setMediaId(42);
        video->setSourceResolution(1920, 1080);
        video->setSourceRotation(90);
        video->setSourceFps(30.0);
        video->setSourceDuration(240000);
        video->setHasAudio(true);
        video->setVolume(0.8f);
        video->setTimeInterpolation(TimeInterpolation::OpticalFlow);
        video->setTimelineIn(96000);
        video->setDuration(48000);
        video->setLabel("Intro Video");
        tl->track(0)->addClip(std::move(video));

        // Add a TitleClip
        auto title = std::make_unique<TitleClip>();
        title->setText("ROUNDTABLE");
        title->setFontFamily("Montserrat");
        title->setFontSize(96.0f);
        title->setBold(true);
        title->setItalic(false);
        title->setAlignment(TextAlign::Center);
        title->setVerticalAlignment(TextVAlign::Bottom);
        title->setTextColor(0xFFFFFFFF);
        title->setBgColor(0x80000000);
        title->setOutlineColor(0xFF000000);
        title->setOutlineWidth(2.5f);
        title->setTimelineIn(144000);
        title->setDuration(72000);
        title->setLabel("Title Card");
        tl->track(0)->addClip(std::move(title));

        // Add AudioClips to Audio 1
        auto audio1 = std::make_unique<AudioClip>();
        audio1->setMediaPath("audio/voice.wav");
        audio1->setMediaId(10);
        audio1->setSampleRate(44100);
        audio1->setChannels(1);
        audio1->setSourceDuration(192000);
        audio1->setAudioStreamIndex(2);   // v27: non-default audio stream
        audio1->setFadeInDuration(2400);
        audio1->setFadeOutDuration(4800);
        audio1->setTimelineIn(0);
        audio1->setDuration(192000);
        audio1->setLabel("Voice Over");
        tl->track(1)->addClip(std::move(audio1));

        // Add an AdjustmentClip to a new video track
        auto* vt2 = tl->addVideoTrack("Video 2");
        vt2->setLocked(true);
        vt2->setMuted(false);
        vt2->setSoloed(true);
        vt2->setHeight(120.0f);

        auto adj = std::make_unique<AdjustmentClip>();
        adj->setBlendMode(3);
        adj->setAffectsSingleTrack(true);
        adj->setTimelineIn(24000);
        adj->setDuration(48000);
        adj->setLabel("Color Grade");
        vt2->addClip(
            std::move(adj), TrackMutationPolicy::BypassLock);

        // Add a transition to Video 1
        Transition t;
        t.type = TransitionType::CrossDissolve;
        t.duration = 4800;
        t.offset = -2400;
        t.param1 = 0.5f;
        t.param2 = 0.0f;
        tl->track(0)->addTransition(t);

        // Add markers
        tl->addMarker(0, "Start", 0xFF00FF00);
        tl->addMarker(96000, "Mid Point", 0xFFFF0000);
        tl->addMarker(480000, "End", 0xFF0000FF);

        // Add assets
        AssetEntry ae;
        ae.type = AssetType::Audio;
        ae.name = "voice.wav";
        ae.path = "audio/voice.wav";
        ae.absolutePath = "C:/project/audio/voice.wav";
        ae.fileSize = 1024000;
        ae.hash = "abc123";
        p->assets()->addAsset(std::move(ae));

        AssetEntry ve;
        ve.type = AssetType::Video;
        ve.name = "intro.mp4";
        ve.path = "videos/intro.mp4";
        ve.absolutePath = "C:/project/videos/intro.mp4";
        ve.fileSize = 50000000;
        ve.hash = "def456";
        p->assets()->addAsset(std::move(ve));

        p->setModified(false);
        return p;
    }
};

TEST_F(SerializerTest, RoundTripInMemory)
{
    auto original = makeTestProject();
    auto data = serializer.serialize(*original);

    // Verify magic header
    ASSERT_GE(data.size(), 32u);
    EXPECT_EQ(data[0], 'R');
    EXPECT_EQ(data[1], 'N');
    EXPECT_EQ(data[2], 'D');
    EXPECT_EQ(data[3], 'T');
    EXPECT_EQ(data[4], 'B');
    EXPECT_EQ(data[5], 'L');
    EXPECT_EQ(data[6], 'v');
    EXPECT_EQ(data[7], '2');

    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    // Settings
    EXPECT_EQ(loaded->settings().resolution().width, 3840u);
    EXPECT_EQ(loaded->settings().resolution().height, 2160u);
    EXPECT_DOUBLE_EQ(loaded->settings().frameRate(), 60.0);
    EXPECT_EQ(loaded->settings().colorSpace(), ColorSpace::Rec709);
    EXPECT_EQ(loaded->settings().sampleRate(), 96000u);
    EXPECT_EQ(loaded->settings().audioBitDepth(), 24u);
    EXPECT_EQ(loaded->settings().exportSettings().codec, "hevc_nvenc");
    EXPECT_EQ(loaded->settings().exportSettings().quality, 18u);
    EXPECT_EQ(loaded->settings().exportSettings().audioBitrate, 320u);
    EXPECT_EQ(loaded->settings().exportSettings().outputPath, "C:/output/video.mp4");

    // Timeline metadata
    EXPECT_EQ(loaded->name(), "Serializer Test");
    EXPECT_EQ(loaded->timeline()->name(), "Main Sequence");
    EXPECT_EQ(loaded->timeline()->playheadPosition(), 48000);
    EXPECT_EQ(loaded->timeline()->inPoint(), 0);
    EXPECT_EQ(loaded->timeline()->outPoint(), 480000);

    // Tracks — on load the V/A divider invariant regroups all video tracks
    // above audio tracks, so the saved order (Video 1, Audio 1, Video 2) loads
    // back as Video 1, Video 2, Audio 1. All track fields are preserved; only
    // the indices change.
    ASSERT_EQ(loaded->timeline()->trackCount(), 3u);
    EXPECT_EQ(loaded->timeline()->track(0)->type(), TrackType::Video);
    EXPECT_EQ(loaded->timeline()->track(0)->name(), "Video 1");
    EXPECT_EQ(loaded->timeline()->track(1)->type(), TrackType::Video);
    EXPECT_EQ(loaded->timeline()->track(1)->name(), "Video 2");
    EXPECT_EQ(loaded->timeline()->track(2)->type(), TrackType::Audio);
    EXPECT_EQ(loaded->timeline()->track(2)->name(), "Audio 1");

    // Track properties (Video 2 — locked, soloed, height 120 — is now at index 1)
    EXPECT_TRUE(loaded->timeline()->track(1)->isLocked());
    EXPECT_FALSE(loaded->timeline()->track(1)->isMuted());
    EXPECT_TRUE(loaded->timeline()->track(1)->isSoloed());
    EXPECT_FLOAT_EQ(loaded->timeline()->track(1)->height(), 120.0f);

    // Modified flag
    EXPECT_FALSE(loaded->isModified());
}

TEST_F(SerializerTest, AudioFxChainRoundTrip)
{
    auto p = Project::createNew("FX Test");
    auto* tl = p->timeline();

    auto audio = std::make_unique<AudioClip>();
    audio->setMediaPath("audio/voice.wav");
    audio->setTimelineIn(0);
    audio->setDuration(96000);

    // Build a chain: EQ (HPF + 2 bands + trim) then Dynamics (all 3 stages).
    auto* eq = static_cast<audiofx::ParametricEQ*>(
        audio->audioFx().add(audiofx::ProcessorKind::ParametricEQ));
    eq->setHighPass(true, 90.0f, 0.8f);
    audiofx::ParametricEQ::Band b;
    b.enabled = true; b.type = audiofx::Biquad::Type::Peaking;
    b.freqHz = 3200.0f; b.gainDb = 4.5f; b.q = 1.3f;
    eq->setBand(0, b);
    eq->setOutputGainDb(-1.5f);

    auto* dyn = static_cast<audiofx::Dynamics*>(
        audio->audioFx().add(audiofx::ProcessorKind::Dynamics));
    dyn->loadVoicePreset();
    dyn->setEnabled(false);  // exercise per-processor enabled flag

    tl->track(1)->addClip(std::move(audio));

    auto data = serializer.serialize(*p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    // Audio clip lands on the audio track (index 1).
    const Track* atrack = nullptr;
    for (size_t i = 0; i < loaded->timeline()->trackCount(); ++i) {
        if (loaded->timeline()->track(i)->type() == TrackType::Audio) {
            atrack = loaded->timeline()->track(i);
            break;
        }
    }
    ASSERT_NE(atrack, nullptr);
    ASSERT_GE(atrack->clipCount(), 1u);
    const auto* aclip = dynamic_cast<const AudioClip*>(atrack->clip(0));
    ASSERT_NE(aclip, nullptr);

    const auto& chain = aclip->audioFx();
    ASSERT_EQ(chain.size(), 2u);

    const auto* leq = dynamic_cast<const audiofx::ParametricEQ*>(&chain.at(0));
    ASSERT_NE(leq, nullptr);
    EXPECT_TRUE(leq->highPassOn());
    EXPECT_FLOAT_EQ(leq->highPassFreq(), 90.0f);
    EXPECT_FLOAT_EQ(leq->highPassQ(), 0.8f);
    EXPECT_TRUE(leq->band(0).enabled);
    EXPECT_FLOAT_EQ(leq->band(0).freqHz, 3200.0f);
    EXPECT_FLOAT_EQ(leq->band(0).gainDb, 4.5f);
    EXPECT_FLOAT_EQ(leq->band(0).q, 1.3f);
    EXPECT_FLOAT_EQ(leq->outputGainDb(), -1.5f);

    const auto* ldyn = dynamic_cast<const audiofx::Dynamics*>(&chain.at(1));
    ASSERT_NE(ldyn, nullptr);
    EXPECT_FALSE(ldyn->isEnabled());
    EXPECT_TRUE(ldyn->gate().enabled);
    EXPECT_TRUE(ldyn->compressor().enabled);
    EXPECT_FLOAT_EQ(ldyn->compressor().makeupDb, 4.0f);  // from loadVoicePreset
    EXPECT_TRUE(ldyn->limiter().enabled);
}

TEST_F(SerializerTest, AudioFxParamProcessorsRoundTrip)
{
    // Reverb / Delay / Distortion save their parameter lists by index.
    auto p = Project::createNew("FX Params");
    auto audio = std::make_unique<AudioClip>();
    audio->setMediaPath("audio/voice.wav");
    audio->setTimelineIn(0);
    audio->setDuration(96000);

    auto& chain = audio->audioFx();
    auto* rev = static_cast<audiofx::ParamProcessor*>(chain.add(audiofx::ProcessorKind::Reverb));
    rev->setParam(audiofx::Reverb::Decay, 2.75f);
    rev->setParam(audiofx::Reverb::Wet, 42.0f);
    auto* del = static_cast<audiofx::ParamProcessor*>(chain.add(audiofx::ProcessorKind::Delay));
    del->setParam(audiofx::Delay::Time, 123.0f);
    del->setParam(audiofx::Delay::PingPong, 1.0f);
    del->setEnabled(false);
    auto* dist = static_cast<audiofx::ParamProcessor*>(chain.add(audiofx::ProcessorKind::Distortion));
    dist->setParam(audiofx::Distortion::Type, audiofx::Distortion::BitCrush);
    p->timeline()->track(1)->addClip(std::move(audio));

    auto loaded = serializer.deserialize(serializer.serialize(*p));
    ASSERT_NE(loaded, nullptr);
    ASSERT_GE(loaded->timeline()->track(1)->clipCount(), 1u);
    const auto* aclip = dynamic_cast<const AudioClip*>(loaded->timeline()->track(1)->clip(0));
    ASSERT_NE(aclip, nullptr);
    const auto& lc = aclip->audioFx();
    ASSERT_EQ(lc.size(), 3u);

    const auto* lrev = dynamic_cast<const audiofx::Reverb*>(&lc.at(0));
    ASSERT_NE(lrev, nullptr);
    EXPECT_FLOAT_EQ(lrev->param(audiofx::Reverb::Decay), 2.75f);
    EXPECT_FLOAT_EQ(lrev->param(audiofx::Reverb::Wet), 42.0f);
    EXPECT_FLOAT_EQ(lrev->param(audiofx::Reverb::RoomSize), 50.0f);   // default kept

    const auto* ldel = dynamic_cast<const audiofx::Delay*>(&lc.at(1));
    ASSERT_NE(ldel, nullptr);
    EXPECT_FALSE(ldel->isEnabled());
    EXPECT_FLOAT_EQ(ldel->param(audiofx::Delay::Time), 123.0f);
    EXPECT_FLOAT_EQ(ldel->param(audiofx::Delay::PingPong), 1.0f);

    const auto* ldist = dynamic_cast<const audiofx::Distortion*>(&lc.at(2));
    ASSERT_NE(ldist, nullptr);
    EXPECT_FLOAT_EQ(ldist->param(audiofx::Distortion::Type),
                    static_cast<float>(audiofx::Distortion::BitCrush));
}

TEST_F(SerializerTest, TrackAudioFxRoundTrip)
{
    auto p = Project::createNew("Track FX");
    Track* a1 = p->timeline()->track(1);
    ASSERT_EQ(a1->type(), TrackType::Audio);
    EXPECT_TRUE(a1->audioFx().empty());
    const uint64_t rev0 = a1->audioFxRevision();

    audiofx::FxChain chain;
    auto* rev = static_cast<audiofx::ParamProcessor*>(chain.add(audiofx::ProcessorKind::Reverb));
    rev->setParam(audiofx::Reverb::Decay, 3.25f);
    a1->setAudioFx(std::move(chain));
    EXPECT_NE(a1->audioFxRevision(), rev0);

    // A snapshot clone keeps the settings AND the revision (playback keeps
    // the running bus across undo snapshots).
    auto dup = a1->cloneForSnapshot();
    ASSERT_EQ(dup->audioFx().size(), 1u);
    EXPECT_EQ(dup->audioFxRevision(), a1->audioFxRevision());

    auto loaded = serializer.deserialize(serializer.serialize(*p));
    ASSERT_NE(loaded, nullptr);
    // Find the audio track by type (loading may insert the V/A divider).
    const Track* la1 = nullptr;
    for (size_t i = 0; i < loaded->timeline()->trackCount(); ++i)
        if (loaded->timeline()->track(i)->type() == TrackType::Audio) {
            la1 = loaded->timeline()->track(i);
            break;
        }
    ASSERT_NE(la1, nullptr);
    ASSERT_EQ(la1->audioFx().size(), 1u);
    const auto* lrev = dynamic_cast<const audiofx::Reverb*>(&la1->audioFx().at(0));
    ASSERT_NE(lrev, nullptr);
    EXPECT_FLOAT_EQ(lrev->param(audiofx::Reverb::Decay), 3.25f);
    // Tracks without effects save nothing and load empty.
    EXPECT_TRUE(loaded->timeline()->track(0)->audioFx().empty());
}

TEST_F(SerializerTest, EssentialSoundRoundTrip)
{
    auto p = Project::createNew("ES");
    auto audio = std::make_unique<AudioClip>();
    audio->setMediaPath("audio/voice.wav");
    audio->setDuration(96000);
    audiofx::EssentialSoundSettings es;
    es.type = audiofx::SoundType::Dialogue;
    es.deEss = true;
    es.deEssAmount = 7.5f;
    es.eqPreset = 3;
    es.loudnessTarget = -16.0f;
    audio->setEssentialSound(es);
    EXPECT_TRUE(audio->hasProcessing());
    EXPECT_EQ(audio->buildProcessingChain().size(), 1u);   // the DeEsser
    p->timeline()->track(1)->addClip(std::move(audio));

    auto loaded = serializer.deserialize(serializer.serialize(*p));
    ASSERT_NE(loaded, nullptr);
    const AudioClip* ac = nullptr;
    for (size_t i = 0; i < loaded->timeline()->trackCount() && !ac; ++i) {
        const Track* t = loaded->timeline()->track(i);
        if (t->type() == TrackType::Audio && t->clipCount() > 0)
            ac = dynamic_cast<const AudioClip*>(t->clip(0));
    }
    ASSERT_NE(ac, nullptr);
    EXPECT_EQ(ac->essentialSound(), es);
}

TEST_F(SerializerTest, SpineClipRoundTrip)
{
    auto original = makeTestProject();
    auto data = serializer.serialize(*original);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    // Video 1 should have 3 clips; first is SpineClip
    ASSERT_GE(loaded->timeline()->track(0)->clipCount(), 1u);
    auto* clip = loaded->timeline()->track(0)->clip(0);
    ASSERT_EQ(clip->clipType(), ClipType::Spine);

    auto* sc = static_cast<SpineClip*>(clip);
    EXPECT_EQ(sc->characterName(), "Modernia");
    EXPECT_EQ(sc->outfit(), "outfit_01");
    EXPECT_EQ(sc->stance(), CharacterStance::Aim);
    EXPECT_EQ(sc->animationName(), "talk_01");
    EXPECT_FALSE(sc->isLooping());
    EXPECT_TRUE(sc->isTalking());
    EXPECT_FLOAT_EQ(sc->animationSpeed(), 1.5f);
    EXPECT_FLOAT_EQ(sc->cropLeft(), 0.1f);
    EXPECT_FLOAT_EQ(sc->cropRight(), 0.2f);
    EXPECT_FLOAT_EQ(sc->cropTop(), 0.0f);
    EXPECT_FLOAT_EQ(sc->cropBottom(), 0.05f);
    EXPECT_EQ(sc->timelineIn(), 0);
    EXPECT_EQ(sc->duration(), 96000);
    EXPECT_EQ(sc->label(), "Modernia Talk");
    EXPECT_EQ(sc->color(), 0xFFFF0000u);
}

TEST_F(SerializerTest, ProjectShowRoundTrip)
{
    auto original = makeTestProject();
    original->setShow("Roundtable Talk");
    auto data = serializer.serialize(*original);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->show(), "Roundtable Talk");
}

TEST_F(SerializerTest, ProjectShowDefaultsEmpty)
{
    // A project with no show assigned should deserialize with an empty show
    // (and old files, which lack the section entirely, behave the same).
    auto original = makeTestProject();
    auto data = serializer.serialize(*original);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(loaded->show().empty());
}

TEST_F(SerializerTest, VideoClipRoundTrip)
{
    auto original = makeTestProject();
    auto data = serializer.serialize(*original);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    ASSERT_GE(loaded->timeline()->track(0)->clipCount(), 2u);
    auto* clip = loaded->timeline()->track(0)->clip(1);
    ASSERT_EQ(clip->clipType(), ClipType::Video);

    auto* vc = static_cast<VideoClip*>(clip);
    EXPECT_EQ(vc->mediaPath(), "videos/intro.mp4");
    EXPECT_EQ(vc->mediaId(), 42u);
    EXPECT_EQ(vc->sourceWidth(), 1920u);
    EXPECT_EQ(vc->sourceHeight(), 1080u);
    EXPECT_EQ(vc->sourceRotation(), 90);
    EXPECT_TRUE(vc->sourceMetadataAuthoritative());
    EXPECT_DOUBLE_EQ(vc->sourceFps(), 30.0);
    EXPECT_EQ(vc->sourceDuration(), 240000);
    EXPECT_TRUE(vc->hasAudio());
    EXPECT_FLOAT_EQ(vc->volume(), 0.8f);
    EXPECT_EQ(vc->timeInterpolation(), TimeInterpolation::OpticalFlow);
    EXPECT_EQ(vc->timelineIn(), 96000);
    EXPECT_EQ(vc->duration(), 48000);
}

// v44: the A/V link survives save/load — before v44 it was never written, so
// linked video/audio came apart every time a project was reopened.
TEST_F(SerializerTest, ClipLinkIdRoundTrip)
{
    auto original = makeTestProject();
    auto findById = [](Timeline* tl, uint64_t id) -> Clip* {
        for (size_t ti = 0; ti < tl->trackCount(); ++ti) {
            Track* tr = tl->track(ti);
            const size_t idx = tr->findClipIndexById(id);
            if (idx < tr->clipCount()) return tr->clip(idx);
        }
        return nullptr;
    };
    Clip* video = nullptr;
    Clip* audio = nullptr;
    Clip* spine = nullptr;
    Clip* adjustment = nullptr;
    for (size_t ti = 0; ti < original->timeline()->trackCount(); ++ti) {
        Track* tr = original->timeline()->track(ti);
        for (size_t ci = 0; ci < tr->clipCount(); ++ci) {
            Clip* c = tr->clip(ci);
            if (c->clipType() == ClipType::Video)      video = c;
            if (c->clipType() == ClipType::Audio)      audio = c;
            if (c->clipType() == ClipType::Spine)      spine = c;
            if (c->clipType() == ClipType::Adjustment) adjustment = c;
        }
    }
    ASSERT_TRUE(video && audio && spine && adjustment);
    video->setLinkId(video->id());
    audio->setLinkId(video->id());
    // Split-derived link ids use the high bit.
    spine->setLinkId(0x8123'4567'89AB'CDEFULL);

    auto loaded = serializer.deserialize(serializer.serialize(*original));
    ASSERT_NE(loaded, nullptr);
    Timeline* ltl = loaded->timeline();
    ASSERT_TRUE(findById(ltl, video->id()) && findById(ltl, audio->id())
                && findById(ltl, spine->id()) && findById(ltl, adjustment->id()));
    EXPECT_EQ(findById(ltl, video->id())->linkId(), video->id());
    EXPECT_EQ(findById(ltl, audio->id())->linkId(), video->id());
    EXPECT_EQ(findById(ltl, spine->id())->linkId(), 0x8123'4567'89AB'CDEFULL);
    // Unlinked clips stay unlinked.
    EXPECT_EQ(findById(ltl, adjustment->id())->linkId(), 0u);
}

TEST_F(SerializerTest, TitleClipMigratesToGraphicOnLoad)
{
    // TitleClip is creation-orphaned; loading a legacy Title record MIGRATES
    // it to a GraphicClip with a TextLayer (plus a background rect layer when
    // the legacy bgColor was non-transparent). Base-clip identity — id (which
    // transitions reference), timing, label — must survive unchanged.
    auto original = makeTestProject();
    const uint64_t titleId = original->timeline()->track(0)->clip(2)->id();

    // Only positional (v1–47) files can hold a Title record.
    auto data = legacy_v47::serialize(*original);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    ASSERT_GE(loaded->timeline()->track(0)->clipCount(), 3u);
    auto* clip = loaded->timeline()->track(0)->clip(2);
    ASSERT_EQ(clip->clipType(), ClipType::Graphic);
    EXPECT_EQ(clip->id(), titleId);
    EXPECT_EQ(clip->timelineIn(), 144000);
    EXPECT_EQ(clip->duration(), 72000);
    EXPECT_EQ(clip->label(), "Title Card");

    auto* gc = static_cast<GraphicClip*>(clip);
    // bgColor 0x80000000 (alpha > 0) → background rect stacked behind text.
    ASSERT_EQ(gc->layerCount(), 2u);
    ASSERT_EQ(gc->layer(0)->layerType(), GraphicLayerType::Shape);
    EXPECT_EQ(static_cast<ShapeLayer*>(gc->layer(0))->fillColor(), 0x80000000u);

    ASSERT_EQ(gc->layer(1)->layerType(), GraphicLayerType::Text);
    auto* tl = static_cast<TextLayer*>(gc->layer(1));
    EXPECT_EQ(tl->text(), "ROUNDTABLE");
    EXPECT_EQ(tl->fontFamily(), "Montserrat");
    EXPECT_FLOAT_EQ(tl->fontSize(), 96.0f);
    EXPECT_GE(tl->fontWeight(), 700);   // legacy bold
    EXPECT_FALSE(tl->isItalic());
    EXPECT_EQ(tl->alignment(), GTextAlign::Center);
    EXPECT_EQ(tl->vAlignment(), GTextVAlign::Bottom);
    ASSERT_FALSE(tl->appearance().fills.empty());
    EXPECT_EQ(tl->appearance().fills[0].color, 0xFFFFFFFFu);
    // outlineWidth 2.5 > 0 → outer stroke
    ASSERT_FALSE(tl->appearance().strokes.empty());
    EXPECT_EQ(tl->appearance().strokes[0].color, 0xFF000000u);
    EXPECT_FLOAT_EQ(tl->appearance().strokes[0].width, 2.5f);
    EXPECT_EQ(tl->appearance().strokes[0].position, StrokePosition::Outer);
}

TEST_F(SerializerTest, AudioClipRoundTrip)
{
    auto original = makeTestProject();
    auto data = serializer.serialize(*original);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    // Audio 1 regroups below the video tracks on load (index 2, not 1).
    ASSERT_GE(loaded->timeline()->track(2)->clipCount(), 1u);
    auto* clip = loaded->timeline()->track(2)->clip(0);
    ASSERT_EQ(clip->clipType(), ClipType::Audio);

    auto* ac = static_cast<AudioClip*>(clip);
    EXPECT_EQ(ac->mediaPath(), "audio/voice.wav");
    EXPECT_EQ(ac->mediaId(), 10u);
    EXPECT_EQ(ac->sampleRate(), 44100u);
    EXPECT_EQ(ac->channels(), 1u);
    EXPECT_EQ(ac->sourceDuration(), 192000);
    EXPECT_EQ(ac->audioStreamIndex(), 2);   // v27 per-clip audio stream
    EXPECT_EQ(ac->fadeInDuration(), 2400);
    EXPECT_EQ(ac->fadeOutDuration(), 4800);
}

// A clip that never had a stream chosen (and every pre-v27 project) must
// load as -1 = auto/best, reproducing the legacy single-stream behavior.
TEST_F(SerializerTest, AudioClipDefaultStreamIsAuto)
{
    auto p = std::make_unique<Project>();
    auto* tl = p->timeline();
    auto* at = tl->addAudioTrack("Audio 1");
    auto audio = std::make_unique<AudioClip>();
    audio->setMediaPath("audio/voice.wav");
    audio->setDuration(48000);
    // Note: audioStreamIndex left at its constructed default.
    EXPECT_EQ(audio->audioStreamIndex(), -1);
    at->addClip(std::move(audio));

    auto data = serializer.serialize(*p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    const AudioClip* ac = nullptr;
    for (size_t ti = 0; ti < loaded->timeline()->trackCount() && !ac; ++ti) {
        auto* tr = loaded->timeline()->track(ti);
        for (size_t ci = 0; ci < tr->clipCount(); ++ci) {
            if (auto* a = dynamic_cast<AudioClip*>(tr->clip(ci))) { ac = a; break; }
        }
    }
    ASSERT_NE(ac, nullptr);
    EXPECT_EQ(ac->audioStreamIndex(), -1);
}

// Pre-v46 files get a ONE-TIME frame alignment onto the canonical grid
// playback and export sample on (FrameTime.h). Older builds re-snapped every
// load onto int(48000/29.97) = 1601, moving correctly placed NTSC cuts by up
// to half a frame. Visual clips snap; audio only follows its linked video;
// free audio keeps its exact position and length; every sequence uses its
// own grid; v46+ files load verbatim.
namespace {
const Clip* findClipById(const Timeline* tl, uint64_t id)
{
    for (size_t ti = 0; ti < tl->trackCount(); ++ti) {
        const Track* tr = tl->track(ti);
        const size_t ci = tr->findClipIndexById(id);
        if (ci < tr->clipCount()) return tr->clip(ci);
    }
    return nullptr;
}
} // namespace

TEST_F(SerializerTest, PreV46FrameAlignSnapsVisualClipsOnceToTheCanonicalGrid)
{
    constexpr RationalFrameRate ntsc{30000, 1001};
    constexpr RationalFrameRate film{24000, 1001};
    auto p = std::make_unique<Project>();
    p->settings().setFrameRate(29.97);
    auto* vt = p->timeline()->addVideoTrack("Video 1");
    auto* at = p->timeline()->addAudioTrack("Audio 1");

    auto onGrid = std::make_unique<VideoClip>();         // frames 300..600
    onGrid->setTimelineIn(frameIndexToTick(300, ntsc));
    onGrid->setDuration(frameIndexToTick(600, ntsc) - frameIndexToTick(300, ntsc));
    const uint64_t onGridId = onGrid->id();
    vt->addClip(std::move(onGrid));

    auto oldGrid = std::make_unique<VideoClip>();        // old 1601 grid, 900..930
    oldGrid->setTimelineIn(900 * 1601);
    oldGrid->setDuration(30 * 1601);
    const uint64_t oldGridId = oldGrid->id();
    oldGrid->setLinkId(oldGridId);
    vt->addClip(std::move(oldGrid));

    auto sliver = std::make_unique<VideoClip>();         // shorter than a frame
    sliver->setTimelineIn(frameIndexToTick(1000, ntsc));
    sliver->setDuration(500);
    const uint64_t sliverId = sliver->id();
    vt->addClip(std::move(sliver));

    auto linked = std::make_unique<AudioClip>();         // companion of oldGrid
    linked->setTimelineIn(900 * 1601);
    linked->setDuration(30 * 1601 + 7);
    linked->setLinkId(oldGridId);
    const uint64_t linkedId = linked->id();
    at->addClip(std::move(linked));

    auto blip = std::make_unique<AudioClip>();           // free sub-frame audio
    blip->setTimelineIn(frameIndexToTick(100, ntsc) + 123);
    blip->setDuration(500);
    const uint64_t blipId = blip->id();
    at->addClip(std::move(blip));

    Timeline* seq2 = p->addSequence("Film");
    seq2->settings().setFrameRate(24000.0 / 1001.0);   // as probed from media
    auto* vt2 = seq2->addVideoTrack("Video 1");
    auto filmClip = std::make_unique<VideoClip>();       // old 2001 grid, 700..724
    filmClip->setTimelineIn(700 * 2001);
    filmClip->setDuration(24 * 2001);
    const uint64_t filmId = filmClip->id();
    vt2->addClip(std::move(filmClip));

    auto bytes = legacy_v47::serialize(*p);
    ASSERT_GE(bytes.size(), 12u);
    ASSERT_EQ(bytes[8], legacy_v47::kVersion);  // LE u32 after magic
    bytes[8] = 45;  // same layout; v46 added no bytes

    auto loaded = serializer.deserialize(bytes);
    ASSERT_NE(loaded, nullptr);
    const Timeline* tl = loaded->sequence(0);
    ASSERT_NE(tl, nullptr);

    const Clip* a = findClipById(tl, onGridId);
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(a->timelineIn(), frameIndexToTick(300, ntsc));   // untouched
    EXPECT_EQ(a->timelineOut(), frameIndexToTick(600, ntsc));

    const Clip* b = findClipById(tl, oldGridId);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->timelineIn(), frameIndexToTick(900, ntsc));   // pulled on-grid
    EXPECT_EQ(b->timelineOut(), frameIndexToTick(930, ntsc));

    const Clip* s = findClipById(tl, sliverId);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->timelineIn(), frameIndexToTick(1000, ntsc));
    EXPECT_EQ(s->timelineOut(), frameIndexToTick(1001, ntsc)); // one whole frame

    const Clip* l = findClipById(tl, linkedId);
    ASSERT_NE(l, nullptr);
    EXPECT_EQ(l->timelineIn(), frameIndexToTick(900, ntsc));   // follows its video
    EXPECT_EQ(l->duration(), 30 * 1601 + 7);                   // length kept

    const Clip* c = findClipById(tl, blipId);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->timelineIn(), frameIndexToTick(100, ntsc) + 123);  // exact
    EXPECT_EQ(c->duration(), 500);

    const Timeline* tl2 = loaded->sequence(1);
    ASSERT_NE(tl2, nullptr);
    const Clip* f = findClipById(tl2, filmId);
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(f->timelineIn(), frameIndexToTick(700, film));   // its own grid
    EXPECT_EQ(f->timelineOut(), frameIndexToTick(724, film));
}

TEST_F(SerializerTest, CurrentFormatLoadKeepsSubFramePositions)
{
    auto p = std::make_unique<Project>();
    p->settings().setFrameRate(29.97);
    auto* vt = p->timeline()->addVideoTrack("Video 1");
    auto* at = p->timeline()->addAudioTrack("Audio 1");

    auto video = std::make_unique<VideoClip>();
    video->setTimelineIn(900 * 1601);
    video->setDuration(30 * 1601);
    const uint64_t videoId = video->id();
    vt->addClip(std::move(video));

    auto audio = std::make_unique<AudioClip>();
    audio->setTimelineIn(48123);
    audio->setDuration(500);
    const uint64_t audioId = audio->id();
    at->addClip(std::move(audio));

    auto loaded = serializer.deserialize(serializer.serialize(*p));
    ASSERT_NE(loaded, nullptr);
    const Clip* v = findClipById(loaded->timeline(), videoId);
    const Clip* a = findClipById(loaded->timeline(), audioId);
    ASSERT_TRUE(v && a);
    EXPECT_EQ(v->timelineIn(), 900 * 1601);
    EXPECT_EQ(v->duration(), 30 * 1601);
    EXPECT_EQ(a->timelineIn(), 48123);
    EXPECT_EQ(a->duration(), 500);
}

TEST_F(SerializerTest, AdjustmentClipRoundTrip)
{
    auto original = makeTestProject();
    auto data = serializer.serialize(*original);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    // The AdjustmentClip lives on "Video 2", which regroups to index 1 on load.
    ASSERT_GE(loaded->timeline()->trackCount(), 3u);
    ASSERT_GE(loaded->timeline()->track(1)->clipCount(), 1u);
    auto* clip = loaded->timeline()->track(1)->clip(0);
    ASSERT_EQ(clip->clipType(), ClipType::Adjustment);

    auto* ac = static_cast<AdjustmentClip*>(clip);
    EXPECT_EQ(ac->blendMode(), 3);
    EXPECT_TRUE(ac->affectsSingleTrack());
    EXPECT_EQ(ac->timelineIn(), 24000);
    EXPECT_EQ(ac->duration(), 48000);
}

TEST_F(SerializerTest, TransitionRoundTrip)
{
    auto original = makeTestProject();
    auto data = serializer.serialize(*original);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    ASSERT_EQ(loaded->timeline()->track(0)->transitionCount(), 1u);
    const Transition* t = loaded->timeline()->track(0)->transition(0);
    ASSERT_NE(t, nullptr);
    EXPECT_EQ(t->type, TransitionType::CrossDissolve);
    EXPECT_EQ(t->duration, 4800);
    EXPECT_EQ(t->offset, -2400);
    EXPECT_FLOAT_EQ(t->param1, 0.5f);
    EXPECT_FLOAT_EQ(t->param2, 0.0f);
}

TEST_F(SerializerTest, MarkerRoundTrip)
{
    auto original = makeTestProject();
    auto data = serializer.serialize(*original);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    auto& markers = loaded->timeline()->markers();
    ASSERT_EQ(markers.size(), 3u);
    EXPECT_EQ(markers[0].time, 0);
    EXPECT_EQ(markers[0].label, "Start");
    EXPECT_EQ(markers[0].color, 0xFF00FF00u);
    EXPECT_EQ(markers[1].time, 96000);
    EXPECT_EQ(markers[1].label, "Mid Point");
    EXPECT_EQ(markers[2].time, 480000);
    EXPECT_EQ(markers[2].label, "End");
}

TEST_F(SerializerTest, AssetRoundTrip)
{
    auto original = makeTestProject();
    auto data = serializer.serialize(*original);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    EXPECT_EQ(loaded->assets()->assetCount(), 2u);

    auto audios = loaded->assets()->findByType(AssetType::Audio);
    ASSERT_EQ(audios.size(), 1u);
    EXPECT_EQ(audios[0]->name, "voice.wav");
    EXPECT_EQ(audios[0]->hash, "abc123");
    EXPECT_EQ(audios[0]->fileSize, 1024000u);

    auto videos = loaded->assets()->findByType(AssetType::Video);
    ASSERT_EQ(videos.size(), 1u);
    EXPECT_EQ(videos[0]->name, "intro.mp4");
}

TEST_F(SerializerTest, EmptyProject)
{
    Project p;
    // Remove default tracks for a truly empty project
    while (p.timeline()->trackCount() > 0)
        p.timeline()->removeTrack(0);

    auto data = serializer.serialize(p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    EXPECT_EQ(loaded->timeline()->trackCount(), 0u);
    EXPECT_EQ(loaded->assets()->assetCount(), 0u);
    EXPECT_EQ(loaded->timeline()->markers().size(), 0u);
}

TEST_F(SerializerTest, OpenSequenceTabsRoundTrip)
{
    auto project = Project::createNew("Tab State Test");
    project->addSequence("Sequence 2");
    project->addSequence("Sequence 3");
    project->setActiveSequence(2);
    project->setOpenSequenceIndices({0, 2});

    auto loaded = serializer.deserialize(serializer.serialize(*project));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->activeSequenceIndex(), 2u);
    EXPECT_EQ(loaded->openSequenceIndices(), (std::vector<size_t>{0, 2}));
}

TEST_F(SerializerTest, ProjectWithoutWorkspaceStateOpensAllSequences)
{
    auto project = Project::createNew("Legacy Tab State Test");
    project->addSequence("Sequence 2");
    project->addSequence("Sequence 3");
    project->setOpenSequenceIndices({1});

    auto data = serializer.serialize(*project);
    ASSERT_TRUE(removeSection(data, ProjectSerializer::Section_WorkspaceState));

    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->openSequenceIndices(), (std::vector<size_t>{0, 1, 2}));
}

TEST_F(SerializerTest, InvalidMagic)
{
    std::vector<uint8_t> data(64, 0);
    data[0] = 'X'; // Wrong magic
    auto result = serializer.deserialize(data);
    EXPECT_EQ(result, nullptr);
}

TEST_F(SerializerTest, TooSmall)
{
    std::vector<uint8_t> data(16, 0);
    auto result = serializer.deserialize(data);
    EXPECT_EQ(result, nullptr);
}

TEST_F(SerializerTest, FutureVersion)
{
    std::vector<uint8_t> data(64, 0);
    // Write correct magic
    data[0] = 'R'; data[1] = 'N'; data[2] = 'D'; data[3] = 'T';
    data[4] = 'B'; data[5] = 'L'; data[6] = 'v'; data[7] = '2';
    // Write future version (999)
    data[8] = 0xE7; data[9] = 0x03; data[10] = 0; data[11] = 0;
    auto result = serializer.deserialize(data);
    EXPECT_EQ(result, nullptr);
}

TEST(BinaryReaderTest, ShortReadFailureIsPersistent)
{
    const uint8_t bytes[] = {0x12, 0x34};
    BinaryReader reader(bytes, sizeof(bytes));

    EXPECT_EQ(reader.readU32(), 0u);
    EXPECT_FALSE(reader.ok());
    const size_t failedAt = reader.errorPosition();

    // A failure cannot be cleared accidentally by a later successful-size read.
    EXPECT_EQ(reader.readU8(), 0u);
    EXPECT_FALSE(reader.ok());
    EXPECT_EQ(reader.position(), 0u);
    EXPECT_EQ(reader.errorPosition(), failedAt);
}

TEST(BinaryReaderTest, InvalidStringAndCountFailBeforeAllocation)
{
    const uint8_t oversizedString[] = {0xFF, 0xFF, 0xFF, 0x7F};
    BinaryReader stringReader(oversizedString, sizeof(oversizedString));
    EXPECT_TRUE(stringReader.readString().empty());
    EXPECT_FALSE(stringReader.ok());

    const uint8_t oversizedCount[] = {0xFF, 0xFF, 0xFF, 0xFF};
    BinaryReader countReader(oversizedCount, sizeof(oversizedCount));
    EXPECT_EQ(countReader.readCount(1000, 1), 0u);
    EXPECT_FALSE(countReader.ok());
}

TEST_F(SerializerTest, RejectsTruncationAtEveryStructuralBoundary)
{
    auto original = makeTestProject();
    const auto complete = serializer.serialize(*original);
    ASSERT_GT(complete.size(), 32u);

    std::set<size_t> cutPoints;
    for (size_t cut = 0; cut < 32; ++cut)
        cutPoints.insert(cut);

    const uint32_t sectionCount = readLe32(complete, 12);
    size_t pos = 32;
    for (uint32_t section = 0; section < sectionCount; ++section) {
        ASSERT_LE(pos + 8, complete.size());
        for (size_t headerByte = 0; headerByte < 8; ++headerByte)
            cutPoints.insert(pos + headerByte);

        const uint32_t payloadSize = readLe32(complete, pos + 4);
        const size_t payloadStart = pos + 8;
        ASSERT_LE(payloadStart + payloadSize, complete.size());
        cutPoints.insert(payloadStart);
        if (payloadSize > 0) {
            cutPoints.insert(payloadStart + payloadSize / 2);
            cutPoints.insert(payloadStart + payloadSize - 1);
        }
        cutPoints.insert(payloadStart + payloadSize);
        pos = payloadStart + payloadSize;
    }
    ASSERT_EQ(pos, complete.size());

    for (const size_t cut : cutPoints) {
        if (cut >= complete.size()) continue;
        SCOPED_TRACE(::testing::Message() << "truncated length=" << cut);
        const std::vector<uint8_t> truncated(complete.begin(), complete.begin() + cut);
        EXPECT_EQ(serializer.deserialize(truncated), nullptr);
    }
}

TEST_F(SerializerTest, RejectsMaliciousSectionAndCollectionCounts)
{
    auto original = makeTestProject();

    auto sectionCountData = serializer.serialize(*original);
    writeLe32(sectionCountData, 12, std::numeric_limits<uint32_t>::max());
    EXPECT_EQ(serializer.deserialize(sectionCountData), nullptr);

    auto sequenceCountData = serializer.serialize(*original);
    const size_t sequences = findSectionPayload(
        sequenceCountData, ProjectSerializer::Section_Sequences);
    ASSERT_NE(sequences, std::string::npos);
    writeLe32(sequenceCountData, sequences, std::numeric_limits<uint32_t>::max());
    EXPECT_EQ(serializer.deserialize(sequenceCountData), nullptr);
}

TEST_F(SerializerTest, RejectsMaliciousSectionAndStringLengths)
{
    auto original = makeTestProject();
    original->setShow("Test Show");

    auto sectionLengthData = serializer.serialize(*original);
    writeLe32(sectionLengthData, 36, std::numeric_limits<uint32_t>::max());
    EXPECT_EQ(serializer.deserialize(sectionLengthData), nullptr);

    auto stringLengthData = serializer.serialize(*original);
    const size_t projectMeta = findSectionPayload(
        stringLengthData, ProjectSerializer::Section_ProjectMeta);
    ASSERT_NE(projectMeta, std::string::npos);
    writeLe32(stringLengthData, projectMeta, std::numeric_limits<uint32_t>::max());
    EXPECT_EQ(serializer.deserialize(stringLengthData), nullptr);
}

TEST_F(SerializerTest, FileRoundTrip)
{
    auto original = makeTestProject();

    auto tempPath = std::filesystem::temp_directory_path() / "test_roundtable.rtp";
    auto backupPath = tempPath;
    backupPath += ".bak";
    auto temporaryPath = tempPath;
    temporaryPath += ".tmp";

    std::error_code cleanupError;
    std::filesystem::remove(tempPath, cleanupError);
    std::filesystem::remove(backupPath, cleanupError);
    std::filesystem::remove(temporaryPath, cleanupError);

    // Save
    bool saved = serializer.save(*original, tempPath);
    ASSERT_TRUE(saved);
    EXPECT_TRUE(std::filesystem::exists(tempPath));

    // Load
    auto loaded = serializer.load(tempPath);
    ASSERT_NE(loaded, nullptr);

    // Verify key data survived
    EXPECT_EQ(loaded->name(), "Serializer Test");
    EXPECT_EQ(loaded->settings().resolution().width, 3840u);
    EXPECT_EQ(loaded->timeline()->trackCount(), 3u);
    EXPECT_FALSE(loaded->isModified());
    EXPECT_EQ(loaded->filePath(), tempPath);

    // Clean up
    std::filesystem::remove(tempPath, cleanupError);
    std::filesystem::remove(backupPath, cleanupError);
    std::filesystem::remove(temporaryPath, cleanupError);
}

TEST_F(SerializerTest, SaveWithStateWritesProposedValuesWithoutMutatingSession)
{
    const auto path = std::filesystem::temp_directory_path() /
                      u8"roundtable_\u7de8\u96c6_save_as.rtp";
    std::filesystem::remove(path);
    auto original = makeTestProject();
    original->setFilePath("source.rtp");
    original->setShow("Original show");
    original->addSequence("Second");
    original->setActiveSequence(1);
    original->setOpenSequenceIndices({0, 1});
    original->setBinItems({{1, "old.mp4", "Old clip", 0xFFFFFFFFu}});
    original->setAudioSyncBlob({42});
    original->setSourceMarkersFor("video.mp4", {{123, "Cut here"}});
    original->setModified(true);

    ProjectSaveState state;
    state.name = "New name";
    state.binItems = {{22, "video.mp4", "Duplicate 1", 0xFF112233u},
                      {23, "video.mp4", "Duplicate 2", 0xFF445566u}};
    state.binFolders = {{"Footage", false, {"video.mp4"}}};
    state.audioSyncBlob = {3, 4, 5};
    state.openSequenceIndices = {1};
    const auto before = serializer.serialize(*original);
    std::string error = "previous error";
    ASSERT_TRUE(serializer.saveWithState(*original, path, state, false, error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(serializer.serialize(*original), before);
    EXPECT_EQ(original->filePath(), "source.rtp");
    EXPECT_TRUE(original->isModified());

    auto saved = serializer.load(path);
    ASSERT_NE(saved, nullptr);
    EXPECT_EQ(saved->name(), state.name);
    EXPECT_EQ(saved->show(), original->show());
    EXPECT_EQ(saved->activeSequenceIndex(), 1u);
    EXPECT_EQ(saved->openSequenceIndices(), state.openSequenceIndices);
    ASSERT_EQ(saved->sequenceCount(), 2u);
    EXPECT_EQ(saved->sequence(0)->name(), "Main Sequence");
    EXPECT_EQ(saved->sequence(0)->trackCount(), 3u);
    EXPECT_EQ(saved->sequence(0)->markers().size(), 3u);
    EXPECT_EQ(saved->assets()->findByType(AssetType::Audio).size(), 1u);
    ASSERT_EQ(saved->binItems().size(), 2u);
    EXPECT_EQ(saved->binItems()[0].id, 22u);
    EXPECT_EQ(saved->binItems()[1].id, 23u);
    EXPECT_EQ(saved->binItems()[1].displayName, "Duplicate 2");
    ASSERT_EQ(saved->binFolders().size(), 1u);
    EXPECT_FALSE(saved->binFolders()[0].expanded);
    const auto markers = saved->sourceMarkersFor("video.mp4");
    ASSERT_EQ(markers.size(), 1u);
    EXPECT_EQ(markers[0].label, "Cut here");
    EXPECT_EQ(saved->audioSyncBlob(), state.audioSyncBlob);
    std::filesystem::remove(path);
}

TEST_F(SerializerTest, SaveWithStateRequiresOverwriteAndPreservesBackup)
{
    const auto folder = std::filesystem::temp_directory_path() /
                        ("roundtable-save-" + std::to_string(std::random_device{}()));
    ASSERT_TRUE(std::filesystem::create_directory(folder));
    const auto path = folder / "existing.rtp";
    auto backup = path;
    backup += ".bak";
    auto project = Project::createNew("Existing destination");
    project->setAudioSyncBlob({9});
    ASSERT_TRUE(serializer.save(*project, path));

    ProjectSaveState state;
    state.name = "Proposed destination";
    state.binFiles = {"file.mov"};
    state.openSequenceIndices = {0};
    std::string error;

    // An existing regular file cannot host a staging file. This exercises an
    // actual open failure even if the test account can bypass ACL checks.
    project->setFilePath(path);
    project->setModified(true);
    const auto before = serializer.serialize(*project);
    EXPECT_FALSE(serializer.saveWithState(*project, path / "blocked.rtp", state, false, error));
    EXPECT_FALSE(error.empty());
    error.clear();
    EXPECT_FALSE(serializer.saveWithState(*project, path, state, false, error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(serializer.serialize(*project), before);
    EXPECT_EQ(project->filePath(), path);
    EXPECT_TRUE(project->isModified());
    EXPECT_FALSE(std::filesystem::exists(backup));
    auto unchanged = serializer.load(path);
    ASSERT_NE(unchanged, nullptr);
    EXPECT_EQ(unchanged->name(), project->name());

    ASSERT_TRUE(serializer.saveWithState(*project, path, state, true, error)) << error;
    EXPECT_TRUE(error.empty());
    auto saved = serializer.load(path);
    ASSERT_NE(saved, nullptr);
    EXPECT_EQ(saved->name(), state.name);
    EXPECT_EQ(saved->binFiles(), state.binFiles);
    EXPECT_TRUE(saved->audioSyncBlob().empty());
    auto previous = serializer.load(backup);
    ASSERT_NE(previous, nullptr);
    EXPECT_EQ(previous->name(), project->name());
    EXPECT_EQ(previous->audioSyncBlob(), project->audioSyncBlob());
    std::filesystem::remove(path);
    std::filesystem::remove(backup);
    EXPECT_TRUE(std::filesystem::is_empty(folder)) << "A staging file was left behind";
    std::filesystem::remove(folder);
}

TEST_F(SerializerTest, RecoverySnapshotKeepsCapturedEditsAndNeverReplacesAnotherCopy)
{
    const auto folder = std::filesystem::temp_directory_path() /
                        ("roundtable-snapshot-" + std::to_string(std::random_device{}()));
    ASSERT_TRUE(std::filesystem::create_directory(folder));
    const auto path = folder / u8"\u6771\u4eac.rtp";
    auto live = Project::createNew("Original");
    live->setFilePath(folder / "manual.rtp");
    live->timeline()->setName("First cut");
    live->setSourceMarkersFor("video.mp4", {{123, "Cue"}});
    live->setAudioSyncBlob({5});
    live->setModified(true);
    ProjectSaveState state;
    state.name = live->name();
    state.openSequenceIndices = {0};
    state.binItems = {{2, "video.mp4", "Take 1", 0xff112233u},
                      {3, "video.mp4", "Take 2", 0xff445566u}};
    state.binFolders = {{"Rushes", false, {"video.mp4"}}};
    state.audioSyncBlob = {1, 2, 3};

    const auto bytes = serializer.serializeWithState(*live, state);
    ASSERT_FALSE(bytes.empty());
    EXPECT_TRUE(live->isModified());
    EXPECT_TRUE(live->binItems().empty());
    EXPECT_EQ(live->audioSyncBlob(), std::vector<uint8_t>{5});

    // A queued writer can start after another edit. It owns no project or UI
    // references and must publish precisely the revision that was queued.
    live->timeline()->setName("Second cut");
    live->setSourceMarkersFor("video.mp4", {{456, "Later cue"}});
    state.audioSyncBlob.clear();
    state.binItems.clear();
    std::string error = "previous failure";
    ASSERT_TRUE(ProjectSerializer::saveSnapshot(bytes, path, error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_TRUE(live->isModified());
    EXPECT_EQ(live->timeline()->name(), "Second cut");
    EXPECT_EQ(live->filePath(), folder / "manual.rtp");
    EXPECT_FALSE(std::filesystem::exists(live->filePath()));

    const auto next = serializer.serializeWithState(*live, state);
    EXPECT_FALSE(ProjectSerializer::saveSnapshot(next, path, error));
    EXPECT_FALSE(error.empty());
    auto recovered = serializer.load(path);
    ASSERT_NE(recovered, nullptr);
    EXPECT_EQ(recovered->timeline()->name(), "First cut");
    EXPECT_EQ(recovered->openSequenceIndices(), state.openSequenceIndices);
    const auto markers = recovered->sourceMarkersFor("video.mp4");
    ASSERT_EQ(markers.size(), 1u);
    EXPECT_EQ(markers.front().label, "Cue");
    ASSERT_EQ(recovered->binItems().size(), 2u);
    EXPECT_EQ(recovered->binItems()[1].id, 3u);
    EXPECT_EQ(recovered->binItems()[1].displayName, "Take 2");
    ASSERT_EQ(recovered->binFolders().size(), 1u);
    EXPECT_FALSE(recovered->binFolders()[0].expanded);
    EXPECT_EQ(recovered->audioSyncBlob(), (std::vector<uint8_t>{1, 2, 3}));
    std::filesystem::remove(path);
    EXPECT_TRUE(std::filesystem::is_empty(folder)) << "Unexpected backup or staging file";
    std::filesystem::remove(folder);
}

TEST_F(SerializerTest, RecoverySkipsInvalidFilesAndLoadsAnOlderSnapshot)
{
    const auto folder = std::filesystem::temp_directory_path() /
                        ("roundtable-recovery-" + std::to_string(std::random_device{}()));
    ASSERT_TRUE(std::filesystem::create_directory(folder));
    const auto older = folder / "older.rtp";
    const auto newest = folder / "newest.rtp";
    auto project = Project::createNew("Still recoverable");
    auto bytes = serializer.serialize(*project);
    std::string error;
    ASSERT_TRUE(ProjectSerializer::saveSnapshot(bytes, older, error)) << error;
    EXPECT_FALSE(ProjectSerializer::saveSnapshot(bytes, older / "blocked.rtp", error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(ProjectSerializer::saveSnapshot({}, newest, error));
    ASSERT_GT(bytes.size(), 32u);
    bytes.pop_back();
    EXPECT_FALSE(ProjectSerializer::saveSnapshot(bytes, newest, error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(std::filesystem::exists(newest));

    EXPECT_EQ(serializer.load(folder), nullptr);
    EXPECT_EQ(serializer.load(newest), nullptr);
    {
        std::ofstream truncated(newest, std::ios::binary);
        ASSERT_TRUE(truncated.write(reinterpret_cast<const char*>(bytes.data()),
                                    static_cast<std::streamsize>(bytes.size())));
    }
    EXPECT_EQ(serializer.load(newest), nullptr);
    std::filesystem::resize_file(newest, 0);
    EXPECT_EQ(serializer.load(newest), nullptr);
    auto fallback = serializer.load(older);
    ASSERT_NE(fallback, nullptr);
    EXPECT_EQ(fallback->name(), project->name());
    std::filesystem::remove(older);
    std::filesystem::remove(newest);
    EXPECT_TRUE(std::filesystem::is_empty(folder));
    std::filesystem::remove(folder);
}

TEST_F(SerializerTest, ReplacingExistingFilePreservesPreviousProjectAsBackup)
{
    const auto path = std::filesystem::temp_directory_path() /
                      "test_roundtable_atomic_replace.rtp";
    auto backupPath = path;
    backupPath += ".bak";
    auto temporaryPath = path;
    temporaryPath += ".tmp";

    std::error_code cleanupError;
    std::filesystem::remove(path, cleanupError);
    std::filesystem::remove(backupPath, cleanupError);
    std::filesystem::remove(temporaryPath, cleanupError);

    auto project = makeTestProject();
    project->setName("Before replacement");
    ASSERT_TRUE(serializer.save(*project, path));

    project->setName("After replacement");
    ASSERT_TRUE(serializer.save(*project, path));

    auto current = serializer.load(path);
    ASSERT_NE(current, nullptr);
    EXPECT_EQ(current->name(), "After replacement");

    auto backup = serializer.load(backupPath);
    ASSERT_NE(backup, nullptr);
    EXPECT_EQ(backup->name(), "Before replacement");
    EXPECT_FALSE(std::filesystem::exists(temporaryPath));

    std::filesystem::remove(path, cleanupError);
    std::filesystem::remove(backupPath, cleanupError);
    std::filesystem::remove(temporaryPath, cleanupError);
}

#ifdef _WIN32
TEST_F(SerializerTest, FailedReplacementReportsFailureAndPreservesProjectAndBackup)
{
    const auto path = std::filesystem::temp_directory_path() /
                      "test_roundtable_locked_replace.rtp";
    auto backupPath = path;
    backupPath += ".bak";
    auto temporaryPath = path;
    temporaryPath += ".tmp";

    std::error_code cleanupError;
    std::filesystem::remove(path, cleanupError);
    std::filesystem::remove(backupPath, cleanupError);
    std::filesystem::remove(temporaryPath, cleanupError);

    auto project = makeTestProject();
    project->setName("Last committed project");
    ASSERT_TRUE(serializer.save(*project, path));

    const std::string priorBackup = "pre-existing backup must survive";
    {
        std::ofstream backupFile(backupPath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(backupFile.is_open());
        backupFile.write(priorBackup.data(),
                         static_cast<std::streamsize>(priorBackup.size()));
        ASSERT_TRUE(backupFile.good());
    }

    // Denying FILE_SHARE_DELETE makes ReplaceFileW fail after staging has
    // succeeded, exercising the promotion/cleanup error boundary.
    HANDLE lockedDestination = ::CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(lockedDestination, INVALID_HANDLE_VALUE);

    project->setName("Uncommitted replacement");
    const bool saved = serializer.save(*project, path);
    ::CloseHandle(lockedDestination);

    EXPECT_FALSE(saved);
    EXPECT_FALSE(std::filesystem::exists(temporaryPath));

    auto current = serializer.load(path);
    ASSERT_NE(current, nullptr);
    EXPECT_EQ(current->name(), "Last committed project");

    std::ifstream backupFile(backupPath, std::ios::binary);
    const std::string backupContents(
        (std::istreambuf_iterator<char>(backupFile)),
        std::istreambuf_iterator<char>());
    EXPECT_EQ(backupContents, priorBackup);

    std::filesystem::remove(path, cleanupError);
    std::filesystem::remove(backupPath, cleanupError);
    std::filesystem::remove(temporaryPath, cleanupError);
}
#endif

TEST_F(SerializerTest, KeyframeTrackRoundTrip)
{
    auto p = Project::createNew("KF Test");

    // Add a spine clip with animated opacity
    auto spine = std::make_unique<SpineClip>();
    spine->setCharacterName("Test");
    spine->setTimelineIn(0);
    spine->setDuration(96000);
    spine->opacity().addKeyframe(0, 0.0f, InterpMode::Linear);
    spine->opacity().addKeyframe(24000, 1.0f, InterpMode::Bezier);
    spine->opacity().addKeyframe(48000, 0.5f, InterpMode::Hold);
    spine->shutterAngle().addKeyframe(0, 90.0f, InterpMode::Linear);
    spine->shutterAngle().addKeyframe(48000, 270.0f, InterpMode::Bezier);
    p->timeline()->track(0)->addClip(std::move(spine));

    auto data = serializer.serialize(*p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    auto* clip = loaded->timeline()->track(0)->clip(0);
    ASSERT_NE(clip, nullptr);

    auto& opTrack = clip->opacity();
    // 3 explicit keyframes survive the round-trip
    ASSERT_GE(opTrack.keyframeCount(), 3u);
    EXPECT_FLOAT_EQ(opTrack.keyframe(0).value, 0.0f);
    EXPECT_FLOAT_EQ(opTrack.keyframe(1).value, 1.0f);
    EXPECT_EQ(opTrack.keyframe(1).interp, InterpMode::Bezier);
    EXPECT_FLOAT_EQ(opTrack.keyframe(2).value, 0.5f);
    EXPECT_EQ(opTrack.keyframe(2).interp, InterpMode::Hold);

    auto& shutterTrack = clip->shutterAngle();
    ASSERT_EQ(shutterTrack.keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(shutterTrack.keyframe(0).value, 90.0f);
    EXPECT_FLOAT_EQ(shutterTrack.keyframe(1).value, 270.0f);
    EXPECT_EQ(shutterTrack.keyframe(1).interp, InterpMode::Bezier);
}

// ═══════════════════════════════════════════════════════════════════════════
// Per-clip-type round-trips for the types makeTestProject() doesn't cover.
// One test per ClipType so the per-type serializer code paths each have a
// dedicated safety net (pre-requisite for the serializer-registry refactor).
// ═══════════════════════════════════════════════════════════════════════════

TEST_F(SerializerTest, ImageClipRoundTrip)
{
    auto p = Project::createNew("Image Test");

    auto img = std::make_unique<ImageClip>();
    img->setMediaPath("images/background.png");
    img->setMediaId(77);
    img->setSourceResolution(2560, 1440);
    img->setCrop(1.5f, 2.5f, 3.5f, 4.5f);
    // Use frame-aligned ticks (tpf=1600 at default settings) — the loader
    // snaps clip boundaries to frame multiples.
    img->setTimelineIn(12800);
    img->setDuration(60800);
    img->setLabel("Background");
    p->timeline()->track(0)->addClip(std::move(img));

    auto data = serializer.serialize(*p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    ASSERT_GE(loaded->timeline()->track(0)->clipCount(), 1u);
    auto* clip = loaded->timeline()->track(0)->clip(0);
    ASSERT_EQ(clip->clipType(), ClipType::Image);

    auto* ic = static_cast<ImageClip*>(clip);
    EXPECT_EQ(ic->mediaPath(), "images/background.png");
    EXPECT_EQ(ic->mediaId(), 77u);
    EXPECT_EQ(ic->sourceWidth(), 2560u);
    EXPECT_EQ(ic->sourceHeight(), 1440u);
    EXPECT_FLOAT_EQ(ic->cropLeft(), 1.5f);
    EXPECT_FLOAT_EQ(ic->cropRight(), 2.5f);
    EXPECT_FLOAT_EQ(ic->cropTop(), 3.5f);
    EXPECT_FLOAT_EQ(ic->cropBottom(), 4.5f);
    EXPECT_EQ(ic->timelineIn(), 12800);
    EXPECT_EQ(ic->duration(), 60800);
    EXPECT_EQ(ic->label(), "Background");
}

namespace {
SequenceClip* addSequenceLink(Project& project, size_t parent, size_t child)
{
    auto clip = std::make_unique<SequenceClip>();
    clip->setSequenceIndex(child);
    clip->setDuration(48000);
    auto* link = clip.get();
    project.sequence(parent)->track(0)->addClip(std::move(clip));
    return link;
}
} // namespace

TEST_F(SerializerTest, NestedSiblingExtractionPreservesTargetTabsAndReopen)
{
    auto p = Project::createNew();
    p->timeline()->setName("A");
    auto* b = p->addSequence("B");
    auto* c = p->addSequence("C");
    p->addSequence("D");
    auto* link = addSequenceLink(*p, 0, 2);
    p->setActiveSequence(2);
    p->setOpenSequenceIndices({0, 2, 3});

    for (int cycle = 0; cycle < 3; ++cycle) {
        auto extracted = p->extractSequence(1);
        ASSERT_EQ(extracted.get(), b);
        EXPECT_EQ(p->sequence(link->sequenceIndex()), c);
        EXPECT_EQ(p->timeline(), c);
        EXPECT_EQ(p->openSequenceIndices(), (std::vector<size_t>{0, 1, 2}));
        auto reopened = serializer.deserialize(serializer.serialize(*p));
        ASSERT_TRUE(reopened);
        const auto* restored = static_cast<const SequenceClip*>(reopened->sequence(0)->track(0)->clip(0));
        ASSERT_TRUE(restored);
        ASSERT_LT(restored->sequenceIndex(), reopened->sequenceCount());
        EXPECT_EQ(reopened->sequence(restored->sequenceIndex())->name(), "C");
        EXPECT_EQ(reopened->timeline()->name(), "C");
        EXPECT_EQ(reopened->openSequenceIndices(), p->openSequenceIndices());
        p->insertSequence(1, std::move(extracted));
        EXPECT_EQ(p->sequence(1), b);
        EXPECT_EQ(p->sequence(link->sequenceIndex()), c);
        EXPECT_EQ(p->timeline(), c);
        EXPECT_EQ(p->openSequenceIndices(), (std::vector<size_t>{0, 2, 3}));
    }
    ASSERT_TRUE(p->removeSequence(1));
    EXPECT_EQ(p->sequence(link->sequenceIndex()), c);
}

TEST_F(SerializerTest, NestedReferencedChildCannotBeExtractedOrRemoved)
{
    auto p = Project::createNew();
    auto* child = p->addSequence("Child");
    p->addSequence("Unrelated");
    addSequenceLink(*p, 0, 1);
    p->setActiveSequence(1);
    p->setOpenSequenceIndices({0, 1});
    p->setModified(false);
    EXPECT_FALSE(p->extractSequence(1));
    EXPECT_FALSE(p->removeSequence(1));
    EXPECT_EQ(p->sequenceCount(), 3u);
    EXPECT_EQ(p->timeline(), child);
    EXPECT_EQ(p->openSequenceIndices(), (std::vector<size_t>{0, 1}));
    EXPECT_FALSE(p->isModified());
}

TEST_F(SerializerTest, NestedInvalidGraphsRefusedOnSaveAndLegacyRead)
{
    auto p = Project::createNew();
    p->addSequence("B");
    p->addSequence("C");
    addSequenceLink(*p, 0, 1);
    addSequenceLink(*p, 1, 2);
    ASSERT_TRUE(serializer.deserialize(legacy_v47::serialize(*p)));
    auto* back = addSequenceLink(*p, 2, 0);
    for (size_t target : {0u, 2u, 99u}) {
        SCOPED_TRACE(target);
        back->setSequenceIndex(target);
        EXPECT_THROW((void)serializer.serialize(*p), std::invalid_argument);
        EXPECT_FALSE(serializer.deserialize(legacy_v47::serialize(*p)));
    }
}

TEST_F(SerializerTest, NestedCyclesAndMissingTargetsRejectedInV48)
{
    auto p = Project::createNew();
    p->addSequence("B");
    p->addSequence("C");
    addSequenceLink(*p, 0, 1);
    auto* link = addSequenceLink(*p, 1, 2);
    link->setSequenceName("Unique nested test link");
    ASSERT_TRUE(p->refreshSequenceReferences());
    EXPECT_TRUE(p->canNestSequence(0, 1)); // simultaneous video and audio
    EXPECT_TRUE(p->canNestSequence(0, 2));
    EXPECT_FALSE(p->canNestSequence(2, 0));
    EXPECT_FALSE(p->canNestSequence(1, 0));
    EXPECT_FALSE(p->canNestSequence(2, 2));
    EXPECT_FALSE(p->canNestSequence(0, 3));

    auto bytes = serializer.serialize(*p);
    ASSERT_EQ(readLe32(bytes, 8), 48u);
    record::RecordWriter subrecord;
    subrecord.writeVarint(1, 2);
    subrecord.writeString(2, link->sequenceName());
    const auto& fields = subrecord.data();
    auto it = std::search(bytes.begin(), bytes.end(), fields.begin(), fields.end());
    ASSERT_NE(it, bytes.end());
    ASSERT_EQ(it[1], 2u);
    for (auto index : {0, 1, 99}) {
        it[1] = static_cast<uint8_t>(index);
        EXPECT_FALSE(serializer.deserialize(bytes));
    }
}

TEST_F(SerializerTest, NestedSnapshotAndDuplicateKeepChildIdentity)
{
    auto p = Project::createNew();
    p->addSequence("B");
    auto* child = p->addSequence("C");
    p->addSequence("D");
    auto* original = addSequenceLink(*p, 0, 2);
    auto* duplicate = p->duplicateSequence(0);
    ASSERT_TRUE(duplicate);
    EXPECT_NE(duplicate->id(), p->sequence(0)->id());
    EXPECT_EQ(original->sequenceId(), child->id());
    auto* copied = static_cast<SequenceClip*>(duplicate->track(0)->clip(0));
    ASSERT_TRUE(copied);
    EXPECT_EQ(copied->sequenceId(), child->id());
    EXPECT_NE(original->id(), copied->id());
    auto snapshot = p->sequence(0)->cloneForSnapshot();
    ASSERT_TRUE(p->removeSequence(1));
    EXPECT_EQ(copied->sequenceIndex(), 1u);
    p->sequence(0)->restoreFrom(*snapshot);
    auto* restored = static_cast<SequenceClip*>(p->sequence(0)->track(0)->clip(0));
    ASSERT_EQ(restored->sequenceId(), child->id());
    // Simulate materializing an older snapshot outside the timeline's
    // ordinary rebind path. Save must resolve the ID without mutating it.
    restored->setSequenceReference(2, child->id());
    ASSERT_EQ(p->resolveSequenceIndex(*restored), 1u);
    const auto before = restored->sequenceIndex();
    auto reopened = serializer.deserialize(serializer.serialize(*p));
    ASSERT_TRUE(reopened);
    const auto* link = static_cast<const SequenceClip*>(reopened->sequence(0)->track(0)->clip(0));
    EXPECT_EQ(link->sequenceIndex(), 1u);
    EXPECT_EQ(link->sequenceId(), reopened->sequence(1)->id());
    EXPECT_EQ(reopened->sequence(1)->name(), "C");
    EXPECT_EQ(restored->sequenceIndex(), before);
    ASSERT_TRUE(p->refreshSequenceReferences());
    EXPECT_EQ(restored->sequenceIndex(), 1u);
}

TEST_F(SerializerTest, NestedDetachedParentCannotSilentlyRelinkToAnotherChild)
{
    auto p = Project::createNew();
    p->addSequence("Child");
    p->addSequence("Spare");
    auto* link = addSequenceLink(*p, 0, 1);
    ASSERT_FALSE(p->canRemoveSequence(1));
    auto parent = p->extractSequence(0);
    ASSERT_TRUE(parent);
    EXPECT_EQ(parent->owningProject(), nullptr);
    ASSERT_EQ(link->sequenceId(), p->sequence(0)->id());
    auto child = p->extractSequence(0);
    ASSERT_TRUE(child);
    EXPECT_EQ(p->resolveSequenceIndex(*link), p->sequenceCount());
    p->setModified(false);
    const auto revision = p->sequenceRevision();
    EXPECT_FALSE(p->insertSequence(0, std::move(parent)));
    ASSERT_TRUE(parent);
    EXPECT_EQ(p->sequenceRevision(), revision);
    EXPECT_FALSE(p->isModified());
    ASSERT_TRUE(p->insertSequence(1, std::move(child)));
    ASSERT_TRUE(p->insertSequence(0, std::move(parent)));
    EXPECT_EQ(p->sequenceRevision(), revision + 2);
    EXPECT_EQ(link->sequenceIndex(), 2u);
    EXPECT_EQ(p->sequence(2)->name(), "Child");
    Project moved(std::move(*p));
    Project assigned;
    const auto prior = assigned.sequenceRevision();
    assigned = std::move(moved);
    EXPECT_NE(assigned.sequenceRevision(), prior);
    for (size_t i = 0; i < assigned.sequenceCount(); ++i)
        EXPECT_EQ(assigned.sequence(i)->owningProject(), &assigned);
}

TEST_F(SerializerTest, NestedLastSequenceReplacementKeepsOneOpenTab)
{
    auto p = Project::createNew();
    const auto original = p->timeline()->id();
    EXPECT_FALSE(p->extractSequence(0));
    EXPECT_EQ(p->timeline()->id(), original);
    ASSERT_TRUE(p->removeSequence(0));
    ASSERT_EQ(p->sequenceCount(), 1u);
    EXPECT_NE(p->timeline()->id(), original);
    EXPECT_EQ(p->activeSequenceIndex(), 0u);
    EXPECT_EQ(p->openSequenceIndices(), (std::vector<size_t>{0}));
    EXPECT_TRUE(p->isModified());
}

TEST_F(SerializerTest, SequenceClipRoundTrip)
{
    auto p = Project::createNew("Nest Test");
    p->addSequence("Other");
    p->addSequence("Episode Intro");

    auto seq = std::make_unique<SequenceClip>();
    seq->setSequenceIndex(2);
    seq->setSequenceName("Episode Intro");
    seq->setTimelineIn(24000);
    seq->setDuration(96000);
    p->timeline()->track(0)->addClip(std::move(seq));

    auto data = serializer.serialize(*p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    ASSERT_GE(loaded->timeline()->track(0)->clipCount(), 1u);
    auto* clip = loaded->timeline()->track(0)->clip(0);
    ASSERT_EQ(clip->clipType(), ClipType::Sequence);

    auto* sc = static_cast<SequenceClip*>(clip);
    EXPECT_EQ(sc->sequenceIndex(), 2u);
    EXPECT_EQ(sc->sequenceName(), "Episode Intro");
    EXPECT_EQ(sc->timelineIn(), 24000);
    EXPECT_EQ(sc->duration(), 96000);
}

TEST_F(SerializerTest, CaptionClipRoundTrip)
{
    auto p = Project::createNew("Caption Test");
    auto* ct = p->timeline()->addCaptionTrack();
    ASSERT_NE(ct, nullptr);

    auto cap = std::make_unique<CaptionClip>();
    cap->setText("Hello there.");
    cap->setSpeaker("Wells");
    cap->setFontFamily("Verdana");
    cap->setFontSize(40.0f);
    cap->setTextColor(0xFFFFEE00);
    cap->setBgColor(0x99000000);
    cap->setPosition(CaptionPosition::Top);
    cap->setTimelineIn(4800);
    cap->setDuration(9600);
    // v31 burn-in style fields (non-default values so the round-trip proves
    // they're actually serialized, not just defaulted).
    cap->setBold(false);
    cap->setOutlineColor(0xFF112233);
    cap->setOutlineWidth(3.0f);
    cap->setShowSpeaker(true);
    cap->setFontStyle("Oblique");
    cap->setItalic(true);
    cap->setSmallCaps(true);
    cap->setUnderline(true);
    cap->setFauxStyles(true, false);
    cap->setTracking(2.5f);
    cap->setLeading(10.0f);
    cap->setAlignment(GTextAlign::Left);
    cap->setTrackStyleName("Interview captions");
    TextStyleRun captionRun;
    captionRun.start = 6;
    captionRun.length = 5;
    captionRun.fontFamily = "Georgia";
    captionRun.fontSize = 52.0f;
    captionRun.fontWeight = 900;
    captionRun.italic = true;
    captionRun.allCaps = true;
    captionRun.tracking = 5.5f;
    captionRun.baselineShift = 3.0f;
    captionRun.leading = 12.0f;
    captionRun.fontStyle = "Bold Italic";
    captionRun.kerning = 3.0f;
    captionRun.tabWidth = 84.0f;
    captionRun.tsume = 12.0f;
    captionRun.fauxBold = true;
    captionRun.underline = true;
    captionRun.superscript = true;
    captionRun.appearance.fillEnabled = true;
    captionRun.appearance.fillColor = 0xFF55AAFFu;
    captionRun.appearance.strokeEnabled = true;
    captionRun.appearance.strokeColor = 0xFF010203u;
    captionRun.appearance.strokeWidth = 4.0f;
    captionRun.appearance.backgroundEnabled = true;
    captionRun.appearance.backgroundColor = 0x66000000u;
    captionRun.overrideMask = TextOverrideCapitalization
        | TextOverrideTracking | TextOverrideBaseline | TextOverrideLeading
        | TextOverrideFontStyle | TextOverrideKerning | TextOverrideTabWidth
        | TextOverrideTsume | TextOverrideFauxStyle | TextOverrideDecoration
        | TextOverrideScript | TextOverrideFill | TextOverrideStroke
        | TextOverrideBackground;
    cap->setStyleRuns({captionRun});
    TextParagraphStyle captionParagraph;
    captionParagraph.start = 0;
    captionParagraph.length = 12;
    captionParagraph.alignment = GTextAlign::Right;
    captionParagraph.rightToLeft = true;
    cap->setParagraphStyles({captionParagraph});
    ct->addClip(std::move(cap));

    auto data = serializer.serialize(*p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    auto* lct = loaded->timeline()->captionTrack();
    ASSERT_NE(lct, nullptr);
    ASSERT_GE(lct->clipCount(), 1u);
    auto* clip = lct->clip(0);
    ASSERT_EQ(clip->clipType(), ClipType::Caption);

    auto* cc = static_cast<CaptionClip*>(clip);
    EXPECT_EQ(cc->text(), "Hello there.");
    EXPECT_EQ(cc->speaker(), "Wells");
    EXPECT_EQ(cc->fontFamily(), "Verdana");
    EXPECT_FLOAT_EQ(cc->fontSize(), 40.0f);
    EXPECT_EQ(cc->textColor(), 0xFFFFEE00u);
    EXPECT_EQ(cc->bgColor(), 0x99000000u);
    EXPECT_EQ(cc->position(), CaptionPosition::Top);
    EXPECT_EQ(cc->timelineIn(), 4800);
    EXPECT_EQ(cc->duration(), 9600);
    // v31 burn-in style fields
    EXPECT_FALSE(cc->isBold());
    EXPECT_EQ(cc->outlineColor(), 0xFF112233u);
    EXPECT_FLOAT_EQ(cc->outlineWidth(), 3.0f);
    EXPECT_TRUE(cc->showSpeaker());
    EXPECT_EQ(cc->fontStyle(), "Oblique");
    EXPECT_TRUE(cc->isItalic());
    EXPECT_TRUE(cc->smallCaps());
    EXPECT_TRUE(cc->underline());
    EXPECT_TRUE(cc->fauxBold());
    EXPECT_FLOAT_EQ(cc->tracking(), 2.5f);
    EXPECT_FLOAT_EQ(cc->leading(), 10.0f);
    EXPECT_EQ(cc->alignment(), GTextAlign::Left);
    EXPECT_EQ(cc->trackStyleName(), "Interview captions");
    ASSERT_EQ(cc->styleRuns().size(), 1u);
    EXPECT_EQ(cc->styleRuns()[0], captionRun);
    ASSERT_EQ(cc->paragraphStyles().size(), 1u);
    EXPECT_EQ(cc->paragraphStyles()[0], captionParagraph);
}

TEST_F(SerializerTest, PngPuppetClipRoundTrip)
{
    auto p = Project::createNew("Puppet Test");

    auto pup = std::make_unique<PngPuppetClip>();
    pup->setCharacterName("Mascot");
    pup->setVariant("winter");
    pup->setFacePath(PngPuppetClip::MouthClosedEyesOpen,   "puppets/mascot/idle.png");
    pup->setFacePath(PngPuppetClip::MouthClosedEyesClosed, "puppets/mascot/blink.png");
    pup->setFacePath(PngPuppetClip::MouthOpenEyesOpen,     "puppets/mascot/talk.png");
    pup->setFacePath(PngPuppetClip::MouthOpenEyesClosed,   "puppets/mascot/talk_blink.png");
    pup->setTalking(true);
    pup->setSeed(1234567u);
    pup->setTalkSwapSeconds(0.11f);
    pup->setBlinkIntervalSeconds(3.25f);
    pup->setBlinkDurationSeconds(0.18f);
    pup->setBreathAmplitude(6.5f);
    pup->setBreathSpeed(0.3f);
    pup->setSwayAmplitude(2.75f);
    pup->setNoMove(true);
    pup->setTimelineIn(0);
    pup->setDuration(48000);
    p->timeline()->track(0)->addClip(std::move(pup));

    auto data = serializer.serialize(*p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    ASSERT_GE(loaded->timeline()->track(0)->clipCount(), 1u);
    auto* clip = loaded->timeline()->track(0)->clip(0);
    ASSERT_EQ(clip->clipType(), ClipType::PngPuppet);

    auto* pc = static_cast<PngPuppetClip*>(clip);
    EXPECT_EQ(pc->characterName(), "Mascot");
    EXPECT_EQ(pc->variant(), "winter");
    EXPECT_EQ(pc->facePath(PngPuppetClip::MouthClosedEyesOpen),   "puppets/mascot/idle.png");
    EXPECT_EQ(pc->facePath(PngPuppetClip::MouthClosedEyesClosed), "puppets/mascot/blink.png");
    EXPECT_EQ(pc->facePath(PngPuppetClip::MouthOpenEyesOpen),     "puppets/mascot/talk.png");
    EXPECT_EQ(pc->facePath(PngPuppetClip::MouthOpenEyesClosed),   "puppets/mascot/talk_blink.png");
    EXPECT_TRUE(pc->isTalking());
    EXPECT_EQ(pc->seed(), 1234567u);
    EXPECT_FLOAT_EQ(pc->talkSwapSeconds(), 0.11f);
    EXPECT_FLOAT_EQ(pc->blinkIntervalSeconds(), 3.25f);
    EXPECT_FLOAT_EQ(pc->blinkDurationSeconds(), 0.18f);
    EXPECT_FLOAT_EQ(pc->breathAmplitude(), 6.5f);
    EXPECT_FLOAT_EQ(pc->breathSpeed(), 0.3f);
    EXPECT_FLOAT_EQ(pc->swayAmplitude(), 2.75f);
    EXPECT_TRUE(pc->noMove());
}

TEST_F(SerializerTest, GraphicClipRoundTrip)
{
    auto p = Project::createNew("Graphic Test");

    auto gfx = std::make_unique<GraphicClip>();
    gfx->setTimelineIn(0);
    gfx->setDuration(72000);

    // Text layer with non-default everything + appearance stacks + keyframes
    auto text = std::make_unique<TextLayer>();
    text->setName("Headline");
    text->setVisible(false);
    text->setLocked(true);
    text->setText("BREAKING NEWS");
    text->setFontFamily("Futura");
    text->setFontSize(88.0f);
    text->setFontWeight(700);
    text->setItalic(true);
    text->setAllCaps(true);
    text->setSmallCaps(false);
    text->setAlignment(GTextAlign::Right);
    text->setVAlignment(GTextVAlign::Bottom);
    text->setBoxWidth(800.0f);
    text->setBoxHeight(200.0f);
    text->setUseParagraphBox(true);
    text->setFontStyleForAll("Condensed Bold");
    text->setKerningForAll(2.0f);
    text->setTabWidthForAll(72.0f);
    text->setTsumeForAll(8.0f);
    text->setFauxStylesForAll(true, false);
    text->setUnderlineForAll(true);
    text->setScriptForAll(false, true);
    text->setRightToLeft(true);
    text->setBackgroundForAll(true, 0x77224466u, 9.0f);
    text->setMaskWithText(true);
    text->setLinkedStyleName("Breaking News Style");
    TextStyleRun regularRun;
    regularRun.start = 0;
    regularRun.length = 9;
    regularRun.fontFamily = "Futura";
    regularRun.fontSize = 88.0f;
    regularRun.fontWeight = 700;
    regularRun.italic = true;
    TextStyleRun accentRun = regularRun;
    accentRun.start = 9;
    accentRun.length = 4;
    accentRun.fontFamily = "Arial";
    accentRun.fontSize = 104.0f;
    accentRun.fontWeight = 900;
    accentRun.italic = false;
    accentRun.smallCaps = true;
    accentRun.tracking = 7.5f;
    accentRun.baselineShift = -4.0f;
    accentRun.leading = 18.0f;
    accentRun.fontStyle = "Black";
    accentRun.kerning = 4.0f;
    accentRun.tabWidth = 96.0f;
    accentRun.tsume = 20.0f;
    accentRun.fauxBold = false;
    accentRun.fauxItalic = true;
    accentRun.underline = false;
    accentRun.superscript = true;
    accentRun.subscript = false;
    accentRun.appearance.fillEnabled = true;
    accentRun.appearance.fillColor = 0xFF00FF88u;
    accentRun.appearance.strokeEnabled = true;
    accentRun.appearance.strokeColor = 0xFF330000u;
    accentRun.appearance.strokeWidth = 6.0f;
    accentRun.appearance.shadowEnabled = true;
    accentRun.appearance.shadowColor = 0x99000000u;
    accentRun.appearance.backgroundEnabled = true;
    accentRun.appearance.backgroundColor = 0x660000FFu;
    accentRun.appearance.backgroundPadding = 7.0f;
    accentRun.overrideMask = TextOverrideCapitalization
        | TextOverrideTracking | TextOverrideBaseline | TextOverrideLeading
        | TextOverrideFontStyle | TextOverrideKerning | TextOverrideTabWidth
        | TextOverrideTsume | TextOverrideFauxStyle | TextOverrideDecoration
        | TextOverrideScript | TextOverrideFill | TextOverrideStroke
        | TextOverrideShadow | TextOverrideBackground;
    text->setStyleRuns({regularRun, accentRun});
    TextParagraphStyle textParagraph;
    textParagraph.start = 0;
    textParagraph.length = 13;
    textParagraph.alignment = GTextAlign::Justify;
    textParagraph.rightToLeft = true;
    text->setParagraphStyles({textParagraph});
    text->tracking().addKeyframe(0, 1.5f, InterpMode::Linear);
    text->tracking().addKeyframe(24000, 3.0f, InterpMode::Linear);
    text->transform().posX.addKeyframe(0, -100.0f, InterpMode::Linear);
    text->transform().posX.addKeyframe(12000, 100.0f, InterpMode::Bezier);
    text->transform().opacity.setDefaultValue(0.85f);
    {
        // The TextLayer ctor seeds a default fill — clear the stacks so the
        // test owns the exact appearance contents.
        text->appearance().fills.clear();
        text->appearance().strokes.clear();
        text->appearance().shadows.clear();
        FillEntry f; f.color = 0xFFFF8800; f.opacity = 0.9f; f.enabled = true;
        text->appearance().fills.push_back(f);
        StrokeEntry s; s.color = 0xFF112233; s.width = 5.0f;
        s.position = StrokePosition::Outer; s.opacity = 0.7f; s.enabled = false;
        text->appearance().strokes.push_back(s);
        ShadowEntry sh; sh.color = 0xAA000000; sh.distance = 12.0f;
        sh.angle = 45.0f; sh.softness = 8.0f; sh.opacity = 0.5f; sh.enabled = true;
        text->appearance().shadows.push_back(sh);
    }
    gfx->addLayer(std::move(text));

    // Shape layer
    auto shape = std::make_unique<ShapeLayer>();
    shape->setName("Lower Third BG");
    shape->setShapeType(ShapeType::RoundedRect);
    shape->setShapeWidth(640.0f);
    shape->setShapeHeight(160.0f);
    shape->setCornerRadius(24.0f);
    shape->setFillColor(0xFF224466);
    gfx->addLayer(std::move(shape));

    p->timeline()->track(0)->addClip(std::move(gfx));

    auto data = serializer.serialize(*p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    ASSERT_GE(loaded->timeline()->track(0)->clipCount(), 1u);
    auto* clip = loaded->timeline()->track(0)->clip(0);
    ASSERT_EQ(clip->clipType(), ClipType::Graphic);

    auto* gc = static_cast<GraphicClip*>(clip);
    ASSERT_EQ(gc->layerCount(), 2u);

    // Layer order must be preserved (rendered bottom-to-top)
    ASSERT_EQ(gc->layer(0)->layerType(), GraphicLayerType::Text);
    auto* tl = static_cast<TextLayer*>(gc->layer(0));
    EXPECT_EQ(tl->name(), "Headline");
    EXPECT_FALSE(tl->isVisible());
    EXPECT_TRUE(tl->isLocked());
    EXPECT_EQ(tl->text(), "BREAKING NEWS");
    EXPECT_EQ(tl->fontFamily(), "Futura");
    EXPECT_FLOAT_EQ(tl->fontSize(), 88.0f);
    EXPECT_EQ(tl->fontWeight(), 700);
    EXPECT_TRUE(tl->isItalic());
    EXPECT_TRUE(tl->allCaps());
    EXPECT_FALSE(tl->smallCaps());
    EXPECT_EQ(tl->alignment(), GTextAlign::Right);
    EXPECT_EQ(tl->vAlignment(), GTextVAlign::Bottom);
    EXPECT_FLOAT_EQ(tl->boxWidth(), 800.0f);
    EXPECT_FLOAT_EQ(tl->boxHeight(), 200.0f);
    EXPECT_TRUE(tl->useParagraphBox());
    EXPECT_EQ(tl->fontStyle(), "Condensed Bold");
    EXPECT_FLOAT_EQ(tl->kerning(), 2.0f);
    EXPECT_FLOAT_EQ(tl->tabWidth(), 72.0f);
    EXPECT_FLOAT_EQ(tl->tsume(), 8.0f);
    EXPECT_TRUE(tl->fauxBold());
    EXPECT_TRUE(tl->underline());
    EXPECT_TRUE(tl->subscript());
    EXPECT_TRUE(tl->rightToLeft());
    EXPECT_TRUE(tl->backgroundEnabled());
    EXPECT_EQ(tl->backgroundColor(), 0x77224466u);
    EXPECT_FLOAT_EQ(tl->backgroundPadding(), 9.0f);
    EXPECT_TRUE(tl->maskWithText());
    EXPECT_EQ(tl->linkedStyleName(), "Breaking News Style");
    ASSERT_EQ(tl->styleRuns().size(), 2u);
    EXPECT_EQ(tl->styleRuns()[0], regularRun);
    EXPECT_EQ(tl->styleRuns()[1], accentRun);
    ASSERT_EQ(tl->paragraphStyles().size(), 1u);
    EXPECT_EQ(tl->paragraphStyles()[0], textParagraph);

    ASSERT_EQ(tl->tracking().keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(tl->tracking().keyframe(1).value, 3.0f);
    ASSERT_EQ(tl->transform().posX.keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(tl->transform().posX.keyframe(0).value, -100.0f);
    EXPECT_EQ(tl->transform().posX.keyframe(1).interp, InterpMode::Bezier);
    EXPECT_FLOAT_EQ(tl->transform().opacity.defaultValue(), 0.85f);

    ASSERT_EQ(tl->appearance().fills.size(), 1u);
    EXPECT_EQ(tl->appearance().fills[0].color, 0xFFFF8800u);
    EXPECT_FLOAT_EQ(tl->appearance().fills[0].opacity, 0.9f);
    ASSERT_EQ(tl->appearance().strokes.size(), 1u);
    EXPECT_EQ(tl->appearance().strokes[0].color, 0xFF112233u);
    EXPECT_FLOAT_EQ(tl->appearance().strokes[0].width, 5.0f);
    EXPECT_EQ(tl->appearance().strokes[0].position, StrokePosition::Outer);
    EXPECT_FALSE(tl->appearance().strokes[0].enabled);
    ASSERT_EQ(tl->appearance().shadows.size(), 1u);
    EXPECT_EQ(tl->appearance().shadows[0].color, 0xAA000000u);
    EXPECT_FLOAT_EQ(tl->appearance().shadows[0].distance, 12.0f);
    EXPECT_FLOAT_EQ(tl->appearance().shadows[0].angle, 45.0f);

    ASSERT_EQ(gc->layer(1)->layerType(), GraphicLayerType::Shape);
    auto* sl = static_cast<ShapeLayer*>(gc->layer(1));
    EXPECT_EQ(sl->name(), "Lower Third BG");
    EXPECT_EQ(sl->shapeType(), ShapeType::RoundedRect);
    EXPECT_FLOAT_EQ(sl->shapeWidth(), 640.0f);
    EXPECT_FLOAT_EQ(sl->shapeHeight(), 160.0f);
    EXPECT_FLOAT_EQ(sl->cornerRadius(), 24.0f);
    EXPECT_EQ(sl->fillColor(), 0xFF224466u);
}

// ═══════════════════════════════════════════════════════════════════════════
// Common writeClip/readClip sections with no prior coverage: the effect
// stack (v10+) and opacity masks (v11+).
// ═══════════════════════════════════════════════════════════════════════════

TEST_F(SerializerTest, EffectStackRoundTrip)
{
    auto p = Project::createNew("FX Stack Test");

    auto video = std::make_unique<VideoClip>();
    video->setMediaPath("videos/clip.mp4");
    video->setTimelineIn(0);
    video->setDuration(48000);

    auto cc = std::make_unique<ColorCorrect>();
    cc->param(0).track.setDefaultValue(0.25f);                    // static value
    cc->param(1).track.addKeyframe(0, -0.5f, InterpMode::Linear); // animated
    cc->param(1).track.addKeyframe(24000, 0.5f, InterpMode::Hold);
    video->effects().addEffect(std::move(cc));

    auto blur = std::make_unique<Blur>();
    blur->param(0).track.setDefaultValue(14.0f);
    blur->setEnabled(false);  // exercise the per-effect enabled flag
    video->effects().addEffect(std::move(blur));

    p->timeline()->track(0)->addClip(std::move(video));

    auto data = serializer.serialize(*p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    auto* clip = loaded->timeline()->track(0)->clip(0);
    ASSERT_NE(clip, nullptr);
    auto& stack = clip->effects();
    ASSERT_EQ(stack.effectCount(), 2u);

    auto& lcc = stack.effect(0);
    EXPECT_EQ(lcc.effectType(), EffectType::ColorCorrect);
    EXPECT_TRUE(lcc.isEnabled());
    EXPECT_FLOAT_EQ(lcc.param(0).track.defaultValue(), 0.25f);
    ASSERT_EQ(lcc.param(1).track.keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(lcc.param(1).track.keyframe(0).value, -0.5f);
    EXPECT_FLOAT_EQ(lcc.param(1).track.keyframe(1).value, 0.5f);
    EXPECT_EQ(lcc.param(1).track.keyframe(1).interp, InterpMode::Hold);

    auto& lblur = stack.effect(1);
    EXPECT_EQ(lblur.effectType(), EffectType::Blur);
    EXPECT_FALSE(lblur.isEnabled());
    EXPECT_FLOAT_EQ(lblur.param(0).track.defaultValue(), 14.0f);
}

TEST_F(SerializerTest, OpacityMaskRoundTrip)
{
    auto p = Project::createNew("Mask Test");

    auto video = std::make_unique<VideoClip>();
    video->setMediaPath("videos/clip.mp4");
    video->setTimelineIn(0);
    video->setDuration(48000);

    OpacityMask ellipse;
    ellipse.shape = MaskShape::Ellipse;
    ellipse.base.centerX = 0.3f;  ellipse.base.centerY = 0.6f;
    ellipse.base.width = 0.4f;    ellipse.base.height = 0.2f;
    ellipse.base.rotation = 30.0f;
    ellipse.feather.setDefaultValue(16.0f);
    ellipse.expansion.setDefaultValue(-4.0f);
    ellipse.maskOpacity.setDefaultValue(0.8f);
    // Keyframed feather (v30): 16 → 32 px
    ellipse.feather.addKeyframe(0, 16.0f);
    ellipse.feather.addKeyframe(24000, 32.0f);
    ellipse.inverted = true;
    ellipse.name = "Vignette";
    const uint64_t ellipseId = ellipse.maskId;
    video->addMask(std::move(ellipse));

    OpacityMask bezier;
    bezier.shape = MaskShape::FreeDrawBezier;
    bezier.name = "Outline";
    MaskVertex v1; v1.x = 0.1f; v1.y = 0.1f; v1.outTanX = 0.05f; v1.outTanY = 0.02f;
    MaskVertex v2; v2.x = 0.9f; v2.y = 0.1f; v2.inTanX = -0.05f;
    MaskVertex v3; v3.x = 0.5f; v3.y = 0.9f; v3.inTanY = -0.03f; v3.outTanY = 0.03f;
    bezier.base.vertices = {v1, v2, v3};
    // Mask Path keyframes (v30): the path animates — second key shifted right
    bezier.pathAnimated = true;
    bezier.addPathKey(0, bezier.base);
    MaskGeometry shifted = bezier.base;
    for (auto& v : shifted.vertices) v.x += 0.1f;
    bezier.addPathKey(48000, shifted);
    bezier.unassigned = true;  // v47: drawn with no Opacity/effect target
    const uint64_t bezierId = bezier.maskId;
    video->addMask(std::move(bezier));

    // Effect mask (v30): a blur limited by a rectangle mask
    {
        auto fx = createEffect(EffectType::Blur);
        ASSERT_NE(fx, nullptr);
        OpacityMask fxMask;
        fxMask.shape = MaskShape::Rectangle;
        fxMask.name = "Blur Region";
        fxMask.base.centerX = 0.25f;
        fxMask.base.width = 0.3f;
        fxMask.feather.setDefaultValue(8.0f);
        EXPECT_NE(fxMask.maskId, ellipseId);
        EXPECT_NE(fxMask.maskId, bezierId);
        fx->addMask(std::move(fxMask));
        video->effects().addEffect(std::move(fx));
    }

    p->timeline()->track(0)->addClip(std::move(video));

    auto data = serializer.serialize(*p);
    auto loaded = serializer.deserialize(data);
    ASSERT_NE(loaded, nullptr);

    auto* clip = loaded->timeline()->track(0)->clip(0);
    ASSERT_NE(clip, nullptr);
    const auto& masks = clip->masks();
    ASSERT_EQ(masks.size(), 2u);

    EXPECT_EQ(masks[0].shape, MaskShape::Ellipse);
    EXPECT_FLOAT_EQ(masks[0].base.centerX, 0.3f);
    EXPECT_FLOAT_EQ(masks[0].base.centerY, 0.6f);
    EXPECT_FLOAT_EQ(masks[0].base.width, 0.4f);
    EXPECT_FLOAT_EQ(masks[0].base.height, 0.2f);
    EXPECT_FLOAT_EQ(masks[0].base.rotation, 30.0f);
    ASSERT_EQ(masks[0].feather.keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(masks[0].feather.evaluate(0), 16.0f);
    EXPECT_FLOAT_EQ(masks[0].feather.evaluate(24000), 32.0f);
    EXPECT_FLOAT_EQ(masks[0].expansion.evaluate(0), -4.0f);
    EXPECT_FLOAT_EQ(masks[0].maskOpacity.evaluate(0), 0.8f);
    EXPECT_TRUE(masks[0].inverted);
    EXPECT_EQ(masks[0].name, "Vignette");
    EXPECT_EQ(masks[0].coordinateSpace, MaskCoordinateSpace::SourceLocal);
    EXPECT_EQ(masks[0].maskId, ellipseId);
    EXPECT_FALSE(masks[0].unassigned);

    EXPECT_EQ(masks[1].shape, MaskShape::FreeDrawBezier);
    ASSERT_EQ(masks[1].base.vertices.size(), 3u);
    EXPECT_FLOAT_EQ(masks[1].base.vertices[0].x, 0.1f);
    EXPECT_FLOAT_EQ(masks[1].base.vertices[0].outTanX, 0.05f);
    EXPECT_FLOAT_EQ(masks[1].base.vertices[1].inTanX, -0.05f);
    EXPECT_FLOAT_EQ(masks[1].base.vertices[2].y, 0.9f);
    EXPECT_FLOAT_EQ(masks[1].base.vertices[2].outTanY, 0.03f);
    EXPECT_EQ(masks[1].coordinateSpace, MaskCoordinateSpace::SourceLocal);
    EXPECT_EQ(masks[1].maskId, bezierId);
    EXPECT_TRUE(masks[1].unassigned);
    // An unassigned mask is kept but renders nothing.
    EXPECT_EQ(evaluateMaskStates(masks, 0).size(), 1u);
    EXPECT_TRUE(clip->hasAssignedMasks());

    // Mask Path keyframes round-trip + interpolation halfway
    EXPECT_TRUE(masks[1].pathAnimated);
    ASSERT_EQ(masks[1].pathKeys.size(), 2u);
    MaskGeometry mid = masks[1].geometryAt(24000);
    ASSERT_EQ(mid.vertices.size(), 3u);
    EXPECT_NEAR(mid.vertices[0].x, 0.15f, 1e-4f);

    // Effect mask round-trip
    ASSERT_EQ(clip->effects().effectCount(), 1u);
    const auto& fx = clip->effects().effect(0);
    ASSERT_EQ(fx.maskCount(), 1u);
    EXPECT_EQ(fx.masks()[0].shape, MaskShape::Rectangle);
    EXPECT_EQ(fx.masks()[0].name, "Blur Region");
    EXPECT_FLOAT_EQ(fx.masks()[0].base.centerX, 0.25f);
    EXPECT_FLOAT_EQ(fx.masks()[0].base.width, 0.3f);
    EXPECT_FLOAT_EQ(fx.masks()[0].feather.evaluate(0), 8.0f);
}

TEST_F(SerializerTest, ColorGradingExtendedStateRoundTrip)
{
    auto p = Project::createNew("Color Grading State Test");
    auto video = std::make_unique<VideoClip>();
    video->setMediaPath("videos/clip.mp4");
    video->setTimelineIn(0);
    video->setDuration(48000);

    auto grading = std::make_unique<ColorGrading>();
    grading->setBasicEnabled(false);
    grading->setCreativeEnabled(false);
    grading->setWheelsEnabled(false);
    grading->setCurvesEnabled(true);
    grading->setHslEnabled(true);
    grading->setVignetteEnabled(false);
    ColorGrading::HslParams hsl;
    hsl.hueCenter = 210.0f;
    hsl.hueWidth = 35.0f;
    hsl.satMin = 15.0f;
    hsl.lumMax = 80.0f;
    hsl.hueShift = -30.0f;
    hsl.satAdjust = 22.0f;
    grading->setHslParams(hsl);
    auto blue = grading->curveLUT(ColorGrading::CurveBlue);
    blue[102] = 0.72f;
    grading->setCurveLUT(ColorGrading::CurveBlue, blue);
    video->effects().addEffect(std::move(grading));
    p->timeline()->track(0)->addClip(std::move(video));

    auto loaded = serializer.deserialize(serializer.serialize(*p));
    ASSERT_NE(loaded, nullptr);
    auto* clip = loaded->timeline()->track(0)->clip(0);
    ASSERT_NE(clip, nullptr);
    ASSERT_EQ(clip->effects().effectCount(), 1u);
    auto& restored = static_cast<ColorGrading&>(clip->effects().effect(0));
    EXPECT_FALSE(restored.basicEnabled());
    EXPECT_FALSE(restored.creativeEnabled());
    EXPECT_FALSE(restored.wheelsEnabled());
    EXPECT_TRUE(restored.curvesEnabled());
    EXPECT_TRUE(restored.hslEnabled());
    EXPECT_FALSE(restored.vignetteEnabled());
    EXPECT_FLOAT_EQ(restored.hslParams().hueCenter, 210.0f);
    EXPECT_FLOAT_EQ(restored.hslParams().hueShift, -30.0f);
    EXPECT_FLOAT_EQ(restored.hslParams().satAdjust, 22.0f);
    EXPECT_FLOAT_EQ(restored.curveLUT(ColorGrading::CurveBlue)[102], 0.72f);
}

// v45 made the vignette Premiere-exact: pre-v45 Amount was inverted (positive
// darkened) and Roundness was 0..100 around 50. Old projects must keep their
// look's intent — values and keyframes remapped; v45 files load verbatim.
TEST_F(SerializerTest, PreV45VignetteAmountAndRoundnessMigrateOnLoad)
{
    auto p = Project::createNew("Vignette Migration");
    auto video = std::make_unique<VideoClip>();
    video->setTimelineIn(0);
    video->setDuration(48000);
    auto grading = std::make_unique<ColorGrading>();
    grading->param(ColorGrading::VignetteAmount).track.setDefaultValue(2.5f);
    auto& round = grading->param(ColorGrading::VignetteRoundness).track;
    round.setDefaultValue(50.0f);
    round.addKeyframe(0, 50.0f);
    round.addKeyframe(24000, 100.0f);
    video->effects().addEffect(std::move(grading));
    p->timeline()->track(0)->addClip(std::move(video));

    auto bytes = legacy_v47::serialize(*p);
    ASSERT_GE(bytes.size(), 12u);
    ASSERT_EQ(bytes[8], legacy_v47::kVersion);  // LE u32 after magic

    auto current = serializer.deserialize(bytes);
    ASSERT_NE(current, nullptr);
    auto& now = static_cast<ColorGrading&>(
        current->timeline()->track(0)->clip(0)->effects().effect(0));
    EXPECT_FLOAT_EQ(now.param(ColorGrading::VignetteAmount).track.defaultValue(), 2.5f);
    const auto& nowRound = now.param(ColorGrading::VignetteRoundness).track;
    ASSERT_EQ(nowRound.keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(nowRound.keyframe(0).value, 50.0f);
    EXPECT_FLOAT_EQ(nowRound.keyframe(1).value, 100.0f);

    bytes[8] = 44;  // same layout; v45 added no bytes
    auto legacy = serializer.deserialize(bytes);
    ASSERT_NE(legacy, nullptr);
    auto& old = static_cast<ColorGrading&>(
        legacy->timeline()->track(0)->clip(0)->effects().effect(0));
    EXPECT_FLOAT_EQ(old.param(ColorGrading::VignetteAmount).track.defaultValue(), -2.5f);
    const auto& oldRound = old.param(ColorGrading::VignetteRoundness).track;
    EXPECT_FLOAT_EQ(oldRound.defaultValue(), 0.0f);
    ASSERT_EQ(oldRound.keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(oldRound.keyframe(0).value, 0.0f);
    EXPECT_FLOAT_EQ(oldRound.keyframe(1).value, 100.0f);
}

TEST_F(SerializerTest, LegacyMasksMigrateForClipAndEffectsOnLoad)
{
    auto project = Project::createNew("Legacy Mask Migration");
    auto video = std::make_unique<VideoClip>();
    video->setSourceResolution(1920, 1080);
    video->setSourceRotation(0); // explicitly probed, including known zero
    video->setDuration(48000);
    video->positionX().addKeyframe(0, 192.0f);
    video->positionX().addKeyframe(100, 384.0f);
    video->positionY().addKeyframe(0, 0.0f);
    video->positionY().addKeyframe(100, 0.0f);

    OpacityMask clipMask;
    clipMask.coordinateSpace = MaskCoordinateSpace::LegacySequenceFrame;
    clipMask.shape = MaskShape::Rectangle;
    clipMask.base.centerX = 0.5f;
    clipMask.base.centerY = 0.5f;
    clipMask.base.width = 0.2f;
    clipMask.base.height = 0.4f;
    clipMask.pathAnimated = true;
    clipMask.addPathKey(0, clipMask.base);
    clipMask.addPathKey(100, clipMask.base);
    video->addMask(std::move(clipMask));

    auto blur = createEffect(EffectType::Blur);
    ASSERT_NE(blur, nullptr);
    OpacityMask effectMask;
    effectMask.coordinateSpace = MaskCoordinateSpace::LegacySequenceFrame;
    effectMask.shape = MaskShape::FreeDrawBezier;
    effectMask.base.vertices = {
        {0.4f, 0.4f, 0, 0, 0, 0},
        {0.6f, 0.4f, 0, 0, 0, 0},
        {0.5f, 0.6f, 0, 0, 0, 0}
    };
    blur->addMask(std::move(effectMask));
    video->effects().addEffect(std::move(blur));
    project->timeline()->track(0)->addClip(std::move(video));

    auto loaded = serializer.deserialize(serializer.serialize(*project));
    ASSERT_NE(loaded, nullptr);
    auto* clip = loaded->timeline()->track(0)->clip(0);
    ASSERT_NE(clip, nullptr);
    ASSERT_EQ(clip->masks().size(), 1u);
    const auto& migrated = clip->masks().front();
    EXPECT_EQ(migrated.coordinateSpace, MaskCoordinateSpace::SourceLocal);
    EXPECT_EQ(migrated.shape, MaskShape::FreeDrawBezier);
    ASSERT_EQ(migrated.pathKeys.size(), 2u);
    ASSERT_EQ(migrated.pathKeys[0].geometry.vertices.size(), 4u);
    EXPECT_NEAR(migrated.pathKeys[0].geometry.vertices[0].x, 0.3f, 1e-5f);
    EXPECT_NEAR(migrated.pathKeys[1].geometry.vertices[0].x, 0.2f, 1e-5f);

    ASSERT_EQ(clip->effects().effectCount(), 1u);
    ASSERT_EQ(clip->effects().effect(0).maskCount(), 1u);
    EXPECT_EQ(clip->effects().effect(0).masks()[0].coordinateSpace,
              MaskCoordinateSpace::SourceLocal);
    EXPECT_NEAR(clip->effects().effect(0).masks()[0].base.vertices[0].x,
                0.3f, 1e-5f);
}

TEST_F(SerializerTest, LegacyRotatedVideoMaskDefersUntilMetadataIsKnown)
{
    auto project = Project::createNew("Deferred Legacy Video Mask");
    project->timeline()->settings().setResolution(100, 100);

    auto video = std::make_unique<VideoClip>();
    // v33 had dimensions but no persisted display rotation. Reproduce that
    // state by deliberately leaving source metadata non-authoritative.
    video->setSourceResolution(100, 100);
    video->setDuration(48000);
    OpacityMask mask;
    mask.coordinateSpace = MaskCoordinateSpace::LegacySequenceFrame;
    mask.shape = MaskShape::FreeDrawBezier;
    mask.base.vertices = {
        {0.2f, 0.3f, -0.05f, 0.0f, 0.1f, 0.0f},
        {0.4f, 0.3f, 0.0f, 0.0f, 0.0f, 0.0f},
        {0.3f, 0.6f, 0.0f, 0.0f, 0.0f, 0.0f}
    };
    video->addMask(mask);
    project->timeline()->track(0)->addClip(std::move(video));

    auto loaded = serializer.deserialize(serializer.serialize(*project));
    ASSERT_NE(loaded, nullptr);
    auto* loadedVideo = dynamic_cast<VideoClip*>(
        loaded->timeline()->track(0)->clip(0));
    ASSERT_NE(loadedVideo, nullptr);
    EXPECT_FALSE(loadedVideo->sourceMetadataAuthoritative());
    ASSERT_EQ(loadedVideo->masks().size(), 1u);
    EXPECT_EQ(loadedVideo->masks()[0].coordinateSpace,
              MaskCoordinateSpace::LegacySequenceFrame);
    EXPECT_NEAR(loadedVideo->masks()[0].base.vertices[0].x, 0.2f, 1.0e-5f);

    // MediaPool later reports the real 90-degree display rotation. Only now
    // is the inverse mapping safe and irreversible migration allowed.
    loadedVideo->setSourceMetadata(100, 100, 90);
    EXPECT_EQ(loadedVideo->migrateLegacyMasksToSourceLocal(
                  100, 100, 100, 100, 90),
              1);
    EXPECT_EQ(loadedVideo->masks()[0].coordinateSpace,
              MaskCoordinateSpace::SourceLocal);
    EXPECT_NEAR(loadedVideo->masks()[0].base.vertices[0].x, 0.3f, 1.0e-5f);
    EXPECT_NEAR(loadedVideo->masks()[0].base.vertices[0].y, 0.8f, 1.0e-5f);
}

// The test exe runs from build/bin/<Config>/, which (like the app's) can hold
// a stray assets/ folder created by earlier runs with the wrong working
// directory.  The application root must still resolve to the source checkout.
TEST(AppPathsTest, DevBuildRootIsTheSourceCheckoutNotTheExeFolder)
{
    namespace fs = std::filesystem;
    const fs::path root = rt::AppPaths::root();
    EXPECT_TRUE(fs::is_regular_file(root / "CMakeLists.txt")) << root.string();
    EXPECT_TRUE(fs::is_directory(rt::AppPaths::assets())) << root.string();
    EXPECT_EQ(rt::AppPaths::assets(), root / "assets");
    EXPECT_TRUE(fs::is_directory(root / "src" / "core")) << root.string();
}
