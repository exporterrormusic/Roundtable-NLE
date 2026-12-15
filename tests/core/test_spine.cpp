/*
 * test_spine.cpp — Tests for Step 8: Spine Engine
 *
 * Tests SpineAtlas, SpineAnimation, SpineEngine, and ModelManager using
 * the real Spine character assets in assets/characters/.
 */

#include <gtest/gtest.h>
#include "spine/ShotPreset.h"

#include <filesystem>
#include <fstream>
#include <random>

namespace {
class ShotPresetSafety : public ::testing::Test {
protected:
    std::filesystem::path root;
    rt::ShotPresetManager manager;

    void SetUp() override
    {
        auto candidate = std::filesystem::temp_directory_path() /
                         ("roundtable-presets-" + std::to_string(std::random_device{}()));
        ASSERT_TRUE(std::filesystem::create_directory(candidate));
        root = std::move(candidate);
    }

    void TearDown() override
    {
        if (!root.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
            EXPECT_FALSE(ec) << ec.message();
        }
    }

    static std::string bytes(const std::filesystem::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    static rt::ShotPreset shot(const std::string& show, const std::string& name, float zoom = 1.0f)
    {
        rt::ShotPreset preset(name);
        preset.setShow(show);
        preset.setCameraZoom(zoom);
        return preset;
    }
};

TEST_F(ShotPresetSafety, ScanNeverMovesLegacyFilesOrWritesRegistry)
{
    const auto legacy = shot("Show", "Intro").toJson();
    std::ofstream(root / "original.json", std::ios::binary) << legacy;
    EXPECT_EQ(manager.scan(root), 1);
    EXPECT_TRUE(manager.hasPreset("Show", "Intro"));
    EXPECT_EQ(bytes(root / "original.json"), legacy);
    EXPECT_FALSE(std::filesystem::exists(root / "Show"));
    EXPECT_FALSE(std::filesystem::exists(root / "_shows.json"));
}

TEST_F(ShotPresetSafety, ConflictingLegacyAndShowCopiesBothSurviveScan)
{
    const auto legacy = shot("Show", "Intro", 2).toJson();
    const auto current = shot("Show", "Intro", 3).toJson();
    ASSERT_TRUE(std::filesystem::create_directory(root / "Show"));
    std::ofstream(root / "Intro.json", std::ios::binary) << legacy;
    std::ofstream(root / "Show/Intro.json", std::ios::binary) << current;
    ASSERT_EQ(manager.scan(root), 1);
    ASSERT_TRUE(manager.load("Show", "Intro"));
    EXPECT_FLOAT_EQ(manager.load("Show", "Intro")->cameraZoom(), 3);
    EXPECT_EQ(bytes(root / "Show/Intro.json"), current);
    EXPECT_EQ(bytes(root / "Intro.json"), legacy);
}

TEST_F(ShotPresetSafety, FilenameAliasesAndReservedNamesCannotOverwriteExistingFiles)
{
    manager.scan(root);
    ASSERT_TRUE(manager.save(shot("", "A_B")));
    const auto original = bytes(root / "A_B.json");
    EXPECT_FALSE(manager.save(shot("", "A:B", 2)));
    EXPECT_FALSE(manager.save(shot("", "a_b", 3)));
    EXPECT_EQ(bytes(root / "A_B.json"), original);
    std::ofstream(root / "_shows.json") << "[]";
    EXPECT_FALSE(manager.save(shot("", "_shows")));
    EXPECT_EQ(bytes(root / "_shows.json"), "[]");
}

TEST_F(ShotPresetSafety, SaveAndDeleteRefuseExternallyReplacedPreset)
{
    manager.scan(root);
    ASSERT_TRUE(manager.save(shot("", "Scene")));
    const auto content = shot("", "Changed externally", 4).toJson();
    std::ofstream(root / "Scene.json", std::ios::binary) << content;
    EXPECT_FALSE(manager.save(shot("", "Scene", 2)));
    EXPECT_FALSE(manager.remove("Scene"));
    EXPECT_EQ(bytes(root / "Scene.json"), content);
    EXPECT_TRUE(manager.hasPreset("Scene"));
}

TEST_F(ShotPresetSafety, FailedSidecarWriteReportsErrorAndKeepsPreviousAlias)
{
    manager.scan(root);
    manager.setAlias("A", "Original");
    const auto original = bytes(root / "_aliases.json");
    ASSERT_FALSE(original.empty());
    ASSERT_TRUE(std::filesystem::create_directory(root / "_aliases.json.tmp"));
    EXPECT_FALSE(manager.setAlias("A", "Changed"));
    EXPECT_FALSE(manager.lastError().empty());
    EXPECT_EQ(manager.displayNameFor("A"), "Original");
    EXPECT_EQ(bytes(root / "_aliases.json"), original);
}

TEST_F(ShotPresetSafety, ExplicitMigrationVerifiesUnknownFieldsAndArchivesOriginalBytes)
{
    const auto source = root / "Old shot.json";
    const std::string json = R"({"name":"Intro","show":"Talk","future":{"option":123}})";
    std::ofstream(source, std::ios::binary) << json;
    ASSERT_EQ(manager.scan(root), 1);
    ASSERT_EQ(manager.legacyPresets().size(), 1u);
    EXPECT_EQ(manager.legacyPresets().front().destination, root / "Talk/Intro.json");
    ASSERT_TRUE(manager.migrateLegacyPreset(source)) << manager.lastError();
    EXPECT_TRUE(manager.legacyPresets().empty());
    EXPECT_FALSE(std::filesystem::exists(source));
    EXPECT_EQ(bytes(root / "Talk/Intro.json"), json);
    EXPECT_EQ(bytes(root / "_legacy/Old shot.json"), json);
    EXPECT_EQ(manager.scan(root), 1);
    EXPECT_FALSE(manager.migrateLegacyPreset(source));
}

TEST_F(ShotPresetSafety, MigrationKeepsConflictsAndCanResumeAfterArchiveFailure)
{
    const auto source = root / "Old.json";
    const auto destination = root / "Talk/Intro.json";
    const auto original = shot("Talk", "Intro").toJson();
    const auto different = shot("Talk", "Intro", 4).toJson();
    std::ofstream(source, std::ios::binary) << original;
    ASSERT_TRUE(std::filesystem::create_directory(root / "Talk"));
    std::ofstream(destination, std::ios::binary) << different;
    manager.scan(root);
    EXPECT_FALSE(manager.migrateLegacyPreset(source));
    EXPECT_EQ(bytes(source), original);
    EXPECT_EQ(bytes(destination), different);
    ASSERT_TRUE(std::filesystem::remove(destination));
    manager.scan(root);
    ASSERT_TRUE(std::filesystem::create_directory(root / "_legacy"));
    const auto archive = root / "_legacy/Old.json";
    std::ofstream(archive) << "previous archive";
    EXPECT_FALSE(manager.migrateLegacyPreset(source));
    EXPECT_EQ(bytes(source), original);
    EXPECT_EQ(bytes(destination), original);
    EXPECT_EQ(bytes(archive), "previous archive");
    ASSERT_TRUE(std::filesystem::remove(archive));
    manager.scan(root);
    EXPECT_TRUE(manager.migrateLegacyPreset(source)) << manager.lastError();
    EXPECT_EQ(bytes(archive), original);
}

TEST_F(ShotPresetSafety, RenameRefusesCollisionAndInterruptedStagingThenPreservesUnicode)
{
    manager.scan(root);
    ASSERT_TRUE(manager.saveNew(shot("", "Original")));
    ASSERT_TRUE(manager.saveNew(shot("", "Existing")));
    const auto before = bytes(root / "Original.json");
    const auto other = bytes(root / "Existing.json");
    EXPECT_FALSE(manager.saveRenamed("Original", shot("", "Existing", 3)));
    EXPECT_EQ(bytes(root / "Existing.json"), other);
    std::ofstream(root / "New.json.tmp") << "partial";
    EXPECT_FALSE(manager.saveRenamed("Original", shot("", "New")));
    EXPECT_EQ(bytes(root / "New.json.tmp"), "partial");
    EXPECT_EQ(bytes(root / "Original.json"), before);
    const std::string show = "\xe6\x9d\xb1";
    const std::string name = "\xc3\x89pisode 1";
    ASSERT_TRUE(manager.saveRenamed("Original", shot(show, name))) << manager.lastError();
    EXPECT_TRUE(std::filesystem::exists(root / u8"東/Épisode 1.json"));
    EXPECT_FALSE(std::filesystem::exists(root / "Original.json"));
    EXPECT_EQ(manager.scan(root), 2);
    EXPECT_TRUE(manager.hasPreset(show, name));
}

TEST_F(ShotPresetSafety, RefusesTraversalDeviceNamesAndRedirectedShowDirectories)
{
    const auto dir = root / "shots";
    ASSERT_TRUE(std::filesystem::create_directory(dir));
    manager.scan(dir);
    for (auto name : {"..", "CON", "aux.txt", "lpt3", "a.", "a ", "A/B", "B\\C", "_aliases"})
        EXPECT_FALSE(manager.save(shot("", name))) << name;
    EXPECT_FALSE(manager.save(shot("..", "Escape")));
    EXPECT_FALSE(manager.save(shot("Thumbnails", "Escape")));
    EXPECT_FALSE(std::filesystem::exists(root / "Escape.json"));
    std::error_code ec;
    std::filesystem::create_directory_symlink(root, dir / "Redirect", ec);
    if (!ec) {
        EXPECT_FALSE(manager.save(shot("Redirect", "Escape")));
        EXPECT_FALSE(std::filesystem::exists(root / "Escape.json"));
    }
}

TEST_F(ShotPresetSafety, MalformedSidecarsAndUntrackedDestinationsStayIntact)
{
    std::ofstream(root / "_shows.json") << "[\"Broken\"";
    manager.scan(root);
    EXPECT_FALSE(manager.addShow("News"));
    EXPECT_TRUE(manager.knownShows().empty());
    EXPECT_EQ(bytes(root / "_shows.json"), "[\"Broken\"");
    std::ofstream(root / "New.json") << "recording";
    EXPECT_FALSE(manager.saveNew(shot("", "New")));
    EXPECT_EQ(bytes(root / "New.json"), "recording");
}
} // namespace

#ifdef ROUNDTABLE_HAS_SPINE

#include "spine/SpineAtlas.h"
#include "spine/AnimationVideoCache.h"
#include "PathUtils.h"
#include "spine/SpineAnimation.h"
#include "spine/SpineEngine.h"
#include "spine/ModelManager.h"
#include "timeline/SpineClip.h"

#include <spine/Animation.h>
#include <spine/AnimationState.h>
#include <spine/SkeletonData.h>

TEST_F(ShotPresetSafety, AnimationScanPreservesMastersAndPartialFiles)
{
    namespace fs = std::filesystem;
    const auto outfit = root / "ProRes" / "Person" / "Outfit";
    ASSERT_TRUE(fs::create_directories(outfit));
    std::ofstream(outfit / "idle.rendering") << "unknown owner";
    std::ofstream(outfit / "idle.mov") << "master";
    std::ofstream(outfit / "idle.mp4") << "partial";
    std::ofstream(outfit / "empty.webm") << "";
    std::ofstream(outfit / "run.mov") << "legacy";
    std::ofstream(outfit / "run.mp4") << "packed";
    rt::AnimationVideoCache cache(nullptr, rt::pathToUtf8(root), rt::pathToUtf8(root));
    cache.scanCacheDirectory();
    cache.scanCacheDirectory();
    EXPECT_EQ(cache.entryCount(), 1u);
    EXPECT_FALSE(cache.hasVideo("Person", "Outfit", "idle"));
    EXPECT_EQ(bytes(outfit / "idle.mov"), "master");
    EXPECT_EQ(bytes(outfit / "idle.mp4"), "partial");
    EXPECT_EQ(bytes(outfit / "idle.rendering"), "unknown owner");
    EXPECT_TRUE(fs::exists(outfit / "empty.webm"));
    const auto* run = cache.getEntry("Person", "Outfit", "run");
    ASSERT_NE(run, nullptr);
    EXPECT_EQ(run->videoPath, outfit / "run.mp4");
    EXPECT_EQ(run->skelModTime, fs::last_write_time(outfit / "run.mp4"));
    EXPECT_EQ(bytes(outfit / "run.mov"), "legacy");
}

#include <filesystem>
#include <fstream>
#include <algorithm>

namespace fs = std::filesystem;

namespace {

class ScopedCharacterAssets
{
public:
    explicit ScopedCharacterAssets(const std::string& name)
        : root(fs::temp_directory_path() / ("roundtable_" + name))
    {
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root);
    }

    ~ScopedCharacterAssets()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void addCharacter(const std::string& name)
    {
        const fs::path outfit = root / "characters" / name / "default";
        fs::create_directories(outfit);
        std::ofstream(outfit / "model.skel", std::ios::binary).put('\0');
        std::ofstream(outfit / "model.atlas") << "test";
    }

    fs::path root;
};

} // namespace

// ─── Test fixture ───────────────────────────────────────────────────────────
// Locates the assets directory relative to the build output
class SpineTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        // Try to find assets dir by walking up from executable location
        // Common build layout: build/tests/ or build/Debug/ etc.
        fs::path candidates[] = {
            fs::path(__FILE__).parent_path().parent_path().parent_path() / "assets",
            fs::current_path() / "assets",
            fs::current_path().parent_path() / "assets",
            fs::current_path().parent_path().parent_path() / "assets",
        };

        for (auto& c : candidates) {
            if (fs::exists(c / "characters")) {
                assetsDir = c.string();
                break;
            }
        }

        hasAssets = !assetsDir.empty();
        if (!hasAssets) {
            // Not a failure — tests that need assets will be skipped
        }
    }

    std::string assetsDir;
    bool hasAssets = false;

    // Helper: find first .atlas file in a character directory
    struct CharFiles {
        std::string skel, atlas, texture;
        bool valid() const { return !skel.empty() && !atlas.empty(); }
    };

    CharFiles findCharFiles(const std::string& charName,
                            const std::string& outfit = "default",
                            const std::string& stance = "") const
    {
        CharFiles result;
        if (!hasAssets) return result;

        fs::path dir = fs::path(assetsDir) / "characters" / charName / outfit;
        if (!stance.empty()) dir = dir / stance;

        if (!fs::exists(dir)) return result;

        for (auto& entry : fs::directory_iterator(dir)) {
            auto ext = entry.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (ext == ".skel") result.skel = entry.path().string();
            else if (ext == ".atlas") result.atlas = entry.path().string();
            else if (ext == ".png") result.texture = entry.path().string();
        }
        return result;
    }
};

// ═════════════════════════════════════════════════════════════════════════════
//  SpineAtlas Tests
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, AtlasDefaultConstruction)
{
    rt::SpineAtlas atlas;
    EXPECT_FALSE(atlas.isLoaded());
    EXPECT_EQ(atlas.pages().size(), 0u);
    EXPECT_EQ(atlas.regions().size(), 0u);
}

TEST_F(SpineTest, AtlasLoadInvalidPath)
{
    rt::SpineAtlas atlas;
    EXPECT_FALSE(atlas.load("nonexistent_path.atlas"));
    EXPECT_FALSE(atlas.isLoaded());
}

TEST_F(SpineTest, AtlasLoadRealFile)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    // Try Crown (4.1) or Modernia (4.0) — either should work
    auto files = findCharFiles("Crown");
    if (!files.valid()) files = findCharFiles("Modernia");
    if (!files.valid()) GTEST_SKIP() << "No character files found";

    rt::SpineAtlas atlas;
    ASSERT_TRUE(atlas.load(files.atlas));
    EXPECT_TRUE(atlas.isLoaded());
    EXPECT_GT(atlas.pages().size(), 0u);
    EXPECT_GT(atlas.regions().size(), 0u);
    EXPECT_NE(atlas.getSpineAtlas(), nullptr);

    // Check page info
    auto& page = atlas.pages()[0];
    EXPECT_GT(page.width, 0);
    EXPECT_GT(page.height, 0);
    EXPECT_TRUE(page.pma);  // All NIKKE atlases use premultiplied alpha
    EXPECT_FALSE(page.texturePath.empty());

    // Check we can find regions
    auto& regions = atlas.regions();
    EXPECT_GT(regions.size(), 10u);  // Characters have many parts

    // Test findRegion
    auto* firstRegion = atlas.findRegion(regions[0].name);
    EXPECT_NE(firstRegion, nullptr);
    EXPECT_EQ(firstRegion->name, regions[0].name);

    // Test findRegion with nonexistent name
    EXPECT_EQ(atlas.findRegion("nonexistent_region_xyz"), nullptr);
}

TEST_F(SpineTest, AtlasLoadFromMemory)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) files = findCharFiles("Modernia");
    if (!files.valid()) GTEST_SKIP() << "No character files found";

    // Read atlas file into memory
    std::ifstream f(files.atlas, std::ios::binary);
    ASSERT_TRUE(f.is_open());
    std::string data((std::istreambuf_iterator<char>(f)),
                      std::istreambuf_iterator<char>());

    auto dir = fs::path(files.atlas).parent_path().string();

    rt::SpineAtlas atlas;
    ASSERT_TRUE(atlas.loadFromMemory(data.c_str(), static_cast<int>(data.size()), dir));
    EXPECT_TRUE(atlas.isLoaded());
    EXPECT_GT(atlas.pages().size(), 0u);
    EXPECT_GT(atlas.regions().size(), 0u);
}

TEST_F(SpineTest, AtlasMove)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "No character files found";

    rt::SpineAtlas atlas1;
    ASSERT_TRUE(atlas1.load(files.atlas));
    auto pageCount = atlas1.pages().size();
    auto regionCount = atlas1.regions().size();

    // Move construct
    rt::SpineAtlas atlas2 = std::move(atlas1);
    EXPECT_TRUE(atlas2.isLoaded());
    EXPECT_EQ(atlas2.pages().size(), pageCount);
    EXPECT_EQ(atlas2.regions().size(), regionCount);
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpineEngine — Version Detection
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, VersionDetection)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    // Modernia default is 4.0
    auto modFiles = findCharFiles("Modernia");
    if (modFiles.valid()) {
        auto ver = rt::SpineEngine::detectVersion(modFiles.skel);
        EXPECT_FALSE(ver.empty());
        EXPECT_TRUE(ver.find("4.") == 0) << "Version: " << ver;
    }

    // Crown default is 4.1
    auto crownFiles = findCharFiles("Crown");
    if (crownFiles.valid()) {
        auto ver = rt::SpineEngine::detectVersion(crownFiles.skel);
        EXPECT_FALSE(ver.empty());
        EXPECT_TRUE(ver.find("4.") == 0) << "Version: " << ver;
    }
}

TEST_F(SpineTest, VersionDetectionInvalidFile)
{
    auto ver = rt::SpineEngine::detectVersion("nonexistent.skel");
    EXPECT_TRUE(ver.empty());
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpineEngine — Path Resolution
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, PathResolution_Default)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto paths = rt::SpineEngine::resolvePaths(assetsDir, "Crown", "default",
                                                rt::CharacterStance::Default);
    if (!paths.valid) GTEST_SKIP() << "Crown not available";

    EXPECT_TRUE(paths.valid);
    EXPECT_FALSE(paths.skelPath.empty());
    EXPECT_FALSE(paths.atlasPath.empty());
    EXPECT_TRUE(fs::exists(paths.skelPath));
    EXPECT_TRUE(fs::exists(paths.atlasPath));
}

TEST_F(SpineTest, PathResolution_Aim)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto paths = rt::SpineEngine::resolvePaths(assetsDir, "Crown", "default",
                                                rt::CharacterStance::Aim);
    if (!paths.valid) GTEST_SKIP() << "Crown aim not available";

    EXPECT_TRUE(paths.valid);
    EXPECT_TRUE(paths.skelPath.find("aim") != std::string::npos);
}

TEST_F(SpineTest, PathResolution_Cover)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto paths = rt::SpineEngine::resolvePaths(assetsDir, "Crown", "default",
                                                rt::CharacterStance::Cover);
    if (!paths.valid) GTEST_SKIP() << "Crown cover not available";

    EXPECT_TRUE(paths.valid);
    EXPECT_TRUE(paths.skelPath.find("cover") != std::string::npos);
}

TEST_F(SpineTest, PathResolution_InvalidChar)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto paths = rt::SpineEngine::resolvePaths(assetsDir, "NonexistentChar", "default",
                                                rt::CharacterStance::Default);
    EXPECT_FALSE(paths.valid);
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpineEngine — Skeleton Loading
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, EngineDefaultConstruction)
{
    rt::SpineEngine engine;
    EXPECT_FALSE(engine.isLoaded());
}

TEST_F(SpineTest, EngineLoadSkeleton)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));
    EXPECT_TRUE(engine.isLoaded());
    EXPECT_FALSE(engine.version().empty());
    EXPECT_GT(engine.skeletonWidth(), 0.0f);
    EXPECT_GT(engine.skeletonHeight(), 0.0f);
}

TEST_F(SpineTest, EngineLoadSkeleton_Modernia)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Modernia");
    if (!files.valid()) GTEST_SKIP() << "Modernia not available";

    // The spine-cpp 4.1 runtime is backward-compatible with 4.0.x skeletons
    // (Modernia is v4.0.47): the version is detected and the skeleton loads.
    rt::SpineEngine engine;
    auto ver = rt::SpineEngine::detectVersion(files.skel);
    EXPECT_FALSE(ver.empty());

    EXPECT_TRUE(engine.loadSkeleton(files.skel, files.atlas));
    EXPECT_TRUE(engine.isLoaded());
}

TEST_F(SpineTest, EngineLoadInvalid)
{
    rt::SpineEngine engine;
    EXPECT_FALSE(engine.loadSkeleton("bad.skel", "bad.atlas"));
    EXPECT_FALSE(engine.isLoaded());
}

// COMPOSE, the timeline and export frame characters by the framing box.
// Red Shoes' live box drifts ~100 units with her particles over the idle
// loop; the framing box must not, whatever the engine is playing.
TEST_F(SpineTest, FramingBoxIsFixedPerAnimation)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Red Shoes");
    if (!files.valid()) GTEST_SKIP() << "Red Shoes not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    // Right after load the skeleton is in its setup pose.
    float sx, sy, sw, sh;
    engine.getBounds(sx, sy, sw, sh);
    ASSERT_GT(sw, 1.0f);
    ASSERT_GT(sh, 1.0f);

    const rt::SpineBox setup = engine.framingBox("");
    EXPECT_FLOAT_EQ(setup.x, sx);
    EXPECT_FLOAT_EQ(setup.y, sy);
    EXPECT_FLOAT_EQ(setup.w, sw);
    EXPECT_FLOAT_EQ(setup.h, sh);

    // Sideways it is the setup pose; up and down it covers the idle's reach.
    const rt::SpineBox idle = engine.framingBox("idle");
    EXPECT_FLOAT_EQ(idle.x, sx);
    EXPECT_FLOAT_EQ(idle.w, sw);
    EXPECT_LE(idle.y, sy);
    EXPECT_GE(idle.y + idle.h, sy + sh);

    engine.animation().setBodyAnimation("idle", true);
    engine.animation().startTalking();
    for (float t : {0.0f, 0.9f, 2.7f, 4.4f}) {
        engine.evaluateAtTime(t, t);
        float x, y, w, h;
        engine.getBounds(x, y, w, h);
        const float slack = 0.01f * idle.h;  // the box is sampled ~30 times a second
        EXPECT_GE(y, idle.y - slack) << "t=" << t;
        EXPECT_LE(y + h, idle.y + idle.h + slack) << "t=" << t;

        const rt::SpineBox again = engine.framingBox("idle");
        EXPECT_FLOAT_EQ(again.x, idle.x);
        EXPECT_FLOAT_EQ(again.y, idle.y);
        EXPECT_FLOAT_EQ(again.w, idle.w);
        EXPECT_FLOAT_EQ(again.h, idle.h);
    }
}

// A tall action pose grows its box upward so the timeline doesn't cut it
// off, without moving it sideways. Each box is measured on its own: export
// used to measure an animation still mixed with the one measured before it.
TEST_F(SpineTest, FramingBoxCoversTallPosesAndIgnoresMeasureOrder)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Black Ark Ranger");
    if (!files.valid()) GTEST_SKIP() << "Black Ark Ranger not available";

    auto first = rt::SpineParsedSkeleton::parseFromFiles(files.skel, files.atlas);
    auto second = rt::SpineParsedSkeleton::parseFromFiles(files.skel, files.atlas);
    ASSERT_TRUE(first && second);
    ASSERT_TRUE(first->skelData->findAnimation("action"));
    ASSERT_TRUE(first->skelData->findAnimation("etc"));

    const rt::SpineBox setup = first->framingBox("");
    const rt::SpineBox action = first->framingBox("action");
    EXPECT_GT(action.y + action.h, setup.y + setup.h + 0.25f * setup.h);
    EXPECT_FLOAT_EQ(action.x, setup.x);
    EXPECT_FLOAT_EQ(action.w, setup.w);

    const rt::SpineBox etcAfterAction = first->framingBox("etc");
    const rt::SpineBox etcAlone = second->framingBox("etc");
    EXPECT_FLOAT_EQ(etcAfterAction.x, etcAlone.x);
    EXPECT_FLOAT_EQ(etcAfterAction.y, etcAlone.y);
    EXPECT_FLOAT_EQ(etcAfterAction.w, etcAlone.w);
    EXPECT_FLOAT_EQ(etcAfterAction.h, etcAlone.h);
    // etc stays inside the setup pose up and down.
    EXPECT_NEAR(etcAlone.h, setup.h, 0.005f * setup.h);
}

// Modernia outfit_02's action reaches well past her setup pose (raised
// parts, a burst ring that expands as it fades): the render grows to hold
// it, while her idle needs no extra room.
TEST_F(SpineTest, ActionReachGrowsTheRenderNotTheCharacter)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Modernia", "outfit_02");
    if (!files.valid()) GTEST_SKIP() << "Modernia outfit_02 not available";

    auto parsed = rt::SpineParsedSkeleton::parseFromFiles(files.skel, files.atlas);
    ASSERT_TRUE(parsed);
    ASSERT_TRUE(parsed->skelData->findAnimation("action"));

    const rt::SpineBox setup = parsed->framingBox("");
    const rt::SpineBox action = parsed->framingBox("action");
    EXPECT_GT(action.h, 1.15f * setup.h);
    EXPECT_FLOAT_EQ(action.x, setup.x);
    EXPECT_FLOAT_EQ(action.w, setup.w);
    EXPECT_GT(rt::spineRenderHeight(1080, setup, action), 1080u);
    EXPECT_EQ(rt::spineRenderHeight(1080, setup, parsed->framingBox("idle")), 1080u);
}

TEST(SpineRenderHeight, HoldsTheReachCentredOnTheSetupPose)
{
    const rt::SpineBox setup{0.0f, 0.0f, 100.0f, 1000.0f};   // centre y = 500
    EXPECT_EQ(rt::spineRenderHeight(1080, setup, setup), 1080u);
    // 300 above the top: 800 from the centre, so 1.6x (centred render).
    EXPECT_EQ(rt::spineRenderHeight(1080, setup, {0.0f, 0.0f, 100.0f, 1300.0f}), 1728u);
    EXPECT_EQ(rt::spineRenderHeight(1080, setup, {0.0f, -300.0f, 100.0f, 1300.0f}), 1728u);
    // Capped at kSpineMaxRenderGrowth.
    EXPECT_EQ(rt::spineRenderHeight(1080, setup, {0.0f, 0.0f, 100.0f, 9000.0f}), 2160u);
    // Always even.
    EXPECT_EQ(rt::spineRenderHeight(271, setup, {0.0f, 0.0f, 100.0f, 1100.0f}) % 2u, 0u);
    // Degenerate boxes change nothing.
    EXPECT_EQ(rt::spineRenderHeight(1080, {}, setup), 1080u);
}

TEST_F(SpineTest, EngineLoadFromClip)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    rt::SpineClip clip;
    clip.setCharacterName("Crown");
    clip.setOutfit("default");
    clip.setStance(rt::CharacterStance::Default);
    clip.setAnimationName("idle");

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadFromClip(clip, assetsDir));
    EXPECT_TRUE(engine.isLoaded());
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpineEngine — Skins
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, EngineSkins)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    auto skins = engine.listSkins();
    EXPECT_GT(skins.size(), 0u);

    // Every skeleton has at least a "default" skin
    bool hasDefault = false;
    for (auto& s : skins) {
        if (s == "default") hasDefault = true;
    }
    EXPECT_TRUE(hasDefault);
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpineAnimation Tests
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, AnimationListAnimations)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    auto anims = engine.animation().listAnimations();
    EXPECT_GT(anims.size(), 0u);

    // Should have an "idle" animation
    bool hasIdle = false;
    for (auto& a : anims) {
        EXPECT_FALSE(a.name.empty());
        EXPECT_GE(a.duration, 0.0f);
        if (a.name == "idle") hasIdle = true;
    }
    EXPECT_TRUE(hasIdle) << "Expected 'idle' animation";
}

TEST_F(SpineTest, AnimationSetBody)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    engine.animation().setBodyAnimation("idle", true);
    EXPECT_EQ(engine.animation().currentBodyAnimation(), "idle");
}

TEST_F(SpineTest, KiloUndoStateReplacementClearsStaleMixingTracks)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Kilo");
    if (!files.valid()) GTEST_SKIP() << "Kilo not available";

    rt::SpineEngine restored;
    ASSERT_TRUE(restored.loadSkeleton(files.skel, files.atlas));

    // Reproduce the timeline sequence: idle -> another expression -> undo
    // back to idle while a face/talk overlay has also existed.
    restored.animation().setBodyAnimation("idle", true);
    restored.evaluateAtTime(0.75f, 0.75f);
    restored.animation().setBodyAnimation("angry", true);
    restored.animation().startTalking();
    restored.evaluateAtTime(0.75f, 0.75f);

    restored.animation().replacePlaybackState("idle", true, false);
    restored.evaluateAtTime(0.75f, 0.75f);

    auto* state = restored.animation().getAnimationState();
    ASSERT_NE(state, nullptr);
    auto* body = state->getCurrent(static_cast<size_t>(rt::AnimTrack::Body));
    ASSERT_NE(body, nullptr);
    EXPECT_EQ(body->getMixingFrom(), nullptr);
    EXPECT_EQ(state->getCurrent(static_cast<size_t>(rt::AnimTrack::Talk)),
              nullptr);
    EXPECT_FALSE(restored.animation().isTalking());

    // The restored pose must be byte-for-byte deterministic with an engine
    // that entered idle directly. Any leftover face/bone state changes these
    // mesh vertices, which is what separated Kilo's eye layers on screen.
    rt::SpineEngine clean;
    ASSERT_TRUE(clean.loadSkeleton(files.skel, files.atlas));
    clean.animation().replacePlaybackState("idle", true, false);
    clean.evaluateAtTime(0.75f, 0.75f);

    const auto restoredMesh = restored.extractMeshes();
    const auto cleanMesh = clean.extractMeshes();
    ASSERT_EQ(restoredMesh.batches.size(), cleanMesh.batches.size());
    for (size_t bi = 0; bi < cleanMesh.batches.size(); ++bi) {
        const auto& actual = restoredMesh.batches[bi];
        const auto& expected = cleanMesh.batches[bi];
        ASSERT_EQ(actual.vertices.size(), expected.vertices.size())
            << "batch " << bi;
        ASSERT_EQ(actual.indices, expected.indices) << "batch " << bi;
        for (size_t vi = 0; vi < expected.vertices.size(); ++vi) {
            EXPECT_FLOAT_EQ(actual.vertices[vi].x, expected.vertices[vi].x)
                << "batch " << bi << " vertex " << vi;
            EXPECT_FLOAT_EQ(actual.vertices[vi].y, expected.vertices[vi].y)
                << "batch " << bi << " vertex " << vi;
        }
    }
}

TEST_F(SpineTest, AnimationHasAnimation)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    EXPECT_TRUE(engine.animation().hasAnimation("idle"));
    EXPECT_FALSE(engine.animation().hasAnimation("nonexistent_animation_xyz"));
}

TEST_F(SpineTest, AnimationTalkDetection)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    // Try each character — at least one should have a talk animation
    bool foundTalk = false;
    for (auto& charName : {"Crown", "Modernia", "Kilo", "Chime", "Dorothy", "Trony"}) {
        auto files = findCharFiles(charName);
        if (!files.valid()) continue;

        rt::SpineEngine engine;
        if (!engine.loadSkeleton(files.skel, files.atlas)) continue;

        auto talkAnim = engine.animation().detectTalkAnimation();
        if (!talkAnim.empty()) {
            foundTalk = true;
            // The detected animation should actually exist
            EXPECT_TRUE(engine.animation().hasAnimation(talkAnim))
                << charName << ": detected '" << talkAnim << "' but it doesn't exist";
        }
    }
    // It's OK if no talk animations are found in test assets
}

TEST_F(SpineTest, AnimationStartStopTalking)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    engine.animation().setBodyAnimation("idle", true);
    EXPECT_FALSE(engine.animation().isTalking());

    engine.animation().startTalking();
    // May or may not be talking depending on whether talk anims exist
    (void)engine.animation().isTalking();

    engine.animation().stopTalking();
    EXPECT_FALSE(engine.animation().isTalking());
}

TEST_F(SpineTest, AnimationSpeed)
{
    rt::SpineAnimation anim;
    anim.setSpeed(2.0f);
    EXPECT_FLOAT_EQ(anim.speed(), 2.0f);
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpineEngine — Update & Evaluate
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, EngineUpdate)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    engine.animation().setBodyAnimation("idle", true);

    // Should not crash
    for (int i = 0; i < 60; ++i) {
        engine.update(1.0f / 30.0f);
    }
}

TEST_F(SpineTest, EngineEvaluateAtTime)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    engine.animation().setBodyAnimation("idle", true);

    // Should not crash
    engine.evaluateAtTime(0.0f);
    engine.evaluateAtTime(0.5f);
    engine.evaluateAtTime(1.0f);
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpineEngine — Mesh Extraction
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, MeshExtraction)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    engine.animation().setBodyAnimation("idle", true);
    engine.update(0.0f);  // Apply initial pose

    auto meshData = engine.extractMeshes();

    // Should have at least one batch
    EXPECT_GT(meshData.batches.size(), 0u);

    // Check batches have valid data
    size_t totalVerts = 0;
    size_t totalIndices = 0;
    for (auto& batch : meshData.batches) {
        EXPECT_GE(batch.texturePageIndex, 0);
        EXPECT_GT(batch.vertices.size(), 0u);
        EXPECT_GT(batch.indices.size(), 0u);
        EXPECT_EQ(batch.indices.size() % 3, 0u) << "Indices should be triangles";

        // Check all indices are valid
        for (auto idx : batch.indices) {
            EXPECT_LT(idx, batch.vertices.size());
        }

        // Check vertex data is reasonable
        for (auto& v : batch.vertices) {
            EXPECT_TRUE(std::isfinite(v.x));
            EXPECT_TRUE(std::isfinite(v.y));
            EXPECT_GE(v.u, 0.0f);
            EXPECT_LE(v.u, 1.0f);
            EXPECT_GE(v.v, 0.0f);
            EXPECT_LE(v.v, 1.0f);
            EXPECT_GE(v.a, 0.0f);
            EXPECT_LE(v.a, 1.0f);
        }

        totalVerts += batch.vertices.size();
        totalIndices += batch.indices.size();
    }

    EXPECT_GT(totalVerts, 0u);
    EXPECT_GT(totalIndices, 0u);

    // Bounds should be non-zero for a loaded character
    EXPECT_NE(meshData.boundsW, 0.0f);
    EXPECT_NE(meshData.boundsH, 0.0f);
}

TEST_F(SpineTest, MeshExtractionMultipleFrames)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    engine.animation().setBodyAnimation("idle", true);

    // Extract meshes at different times
    for (int frame = 0; frame < 10; ++frame) {
        engine.update(1.0f / 30.0f);
        auto meshData = engine.extractMeshes();
        EXPECT_GT(meshData.batches.size(), 0u) << "Frame " << frame;
    }
}

TEST_F(SpineTest, MeshVertexColorsUsePremultipliedAlpha)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Chime");
    if (!files.valid()) GTEST_SKIP() << "Chime not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));
    engine.animation().setBodyAnimation("idle", true);
    ASSERT_EQ(engine.animation().currentBodyAnimation(), "idle");
    engine.animation().startTalking();

    size_t translucentVertices = 0;
    size_t nonPremultipliedVertices = 0;
    float maxRgbAlphaExcess = 0.0f;
    for (int sample = 0; sample <= 60; ++sample) {
        const float time = static_cast<float>(sample) / 30.0f;
        engine.evaluateAtTime(time, time);

        const auto meshData = engine.extractMeshes();
        for (const auto& batch : meshData.batches) {
            for (const auto& vertex : batch.vertices) {
                if (vertex.a < 1.0f) ++translucentVertices;
                const float excess = std::max({vertex.r, vertex.g, vertex.b}) - vertex.a;
                if (excess > 1e-6f) {
                    ++nonPremultipliedVertices;
                    maxRgbAlphaExcess = std::max(maxRgbAlphaExcess, excess);
                }
            }
        }
    }

    EXPECT_GT(translucentVertices, 0u)
        << "Chime should exercise slot/attachment alpha in this regression";
    EXPECT_EQ(nonPremultipliedVertices, 0u)
        << "Worst RGB-over-alpha excess: " << maxRgbAlphaExcess;
}

TEST_F(SpineTest, HiddenAttachmentsAreOmittedFromMeshes)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Grave the Great (GraGre)");
    if (!files.valid()) GTEST_SKIP() << "Grave not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));
    size_t partialRemoved = 0;
    size_t fullRemoved = 0;
    for (const auto& anim : engine.animation().listAnimations()) {
        engine.animation().setBodyAnimation(anim.name, true);
        for (int sample = 0; sample <= 20; ++sample) {
            const float time = anim.duration > 0.0f
                ? anim.duration * static_cast<float>(sample) / 20.0f
                : 0.0f;
            engine.evaluateAtTime(time);

            auto indexCount = [](const rt::SpineRenderData& data) {
                size_t count = 0;
                for (const auto& batch : data.batches)
                    count += batch.indices.size();
                return count;
            };

            engine.setHiddenAttachmentNames({});
            const size_t visible = indexCount(engine.extractMeshes());
            engine.setHiddenAttachmentNames(
                {"add_blue1", "add_blue2", "eff_eye"});
            const size_t partial = indexCount(engine.extractMeshes());
            engine.setHiddenAttachmentNames(
                {"add_blue1", "add_blue2",
                 "add_eff1", "add_eff2", "add_eff3", "add_eff4",
                 "eff_eye",
                 "fx_se_5", "fx_se_6", "fx_se_7", "fx_se_8", "fx_se_9",
                 "fx_se_10", "fx_se_11", "fx_se_12", "fx_se_13", "fx_se_14"});
            const size_t full = indexCount(engine.extractMeshes());

            partialRemoved += visible - partial;
            fullRemoved += visible - full;
        }
    }

    EXPECT_GT(partialRemoved, 0u);
    EXPECT_GT(fullRemoved, partialRemoved);

    // Match the Roundtable preset that exposed the artifact: looping idle on
    // the body track with talking enabled on the overlay track.
    engine.animation().setBodyAnimation("idle", true);
    engine.animation().startTalking();
    size_t talkingPartialRemoved = 0;
    size_t talkingFullRemoved = 0;
    for (int sample = 0; sample <= 60; ++sample) {
        const float time = static_cast<float>(sample) / 30.0f;
        engine.evaluateAtTime(time, time);
        auto countIndices = [](const rt::SpineRenderData& data) {
            size_t count = 0;
            for (const auto& batch : data.batches)
                count += batch.indices.size();
            return count;
        };
        engine.setHiddenAttachmentNames({});
        const size_t visible = countIndices(engine.extractMeshes());
        engine.setHiddenAttachmentNames(
            {"add_blue1", "add_blue2", "eff_eye"});
        const size_t partial = countIndices(engine.extractMeshes());
        engine.setHiddenAttachmentNames(
            {"add_blue1", "add_blue2",
             "add_eff1", "add_eff2", "add_eff3", "add_eff4",
             "eff_eye",
             "fx_se_5", "fx_se_6", "fx_se_7", "fx_se_8", "fx_se_9",
             "fx_se_10", "fx_se_11", "fx_se_12", "fx_se_13", "fx_se_14"});
        const size_t full = countIndices(engine.extractMeshes());
        talkingPartialRemoved += visible - partial;
        talkingFullRemoved += visible - full;
    }
    EXPECT_GT(talkingPartialRemoved, 0u);
    EXPECT_GT(talkingFullRemoved, talkingPartialRemoved);
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpineEngine — Bounds
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, EngineBounds)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    engine.animation().setBodyAnimation("idle", true);
    engine.update(0.0f);

    float x, y, w, h;
    engine.getBounds(x, y, w, h);
    EXPECT_GT(w, 0.0f);
    EXPECT_GT(h, 0.0f);
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpineEngine — Position & Scale
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, EnginePositionAndScale)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(files.skel, files.atlas));

    // Should not crash
    engine.setPosition(100.0f, 200.0f);
    engine.setScale(0.5f, 0.5f);
    engine.animation().setBodyAnimation("idle", true);
    engine.update(0.0f);
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpineEngine — Move semantics
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, EngineMove)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    auto files = findCharFiles("Crown");
    if (!files.valid()) GTEST_SKIP() << "Crown not available";

    rt::SpineEngine engine1;
    ASSERT_TRUE(engine1.loadSkeleton(files.skel, files.atlas));

    rt::SpineEngine engine2 = std::move(engine1);
    EXPECT_TRUE(engine2.isLoaded());
}

// ═════════════════════════════════════════════════════════════════════════════
//  ModelManager Tests
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, ModelManagerDefaultConstruction)
{
    rt::ModelManager mgr;
    EXPECT_FALSE(mgr.isScanned());
    EXPECT_EQ(mgr.entries().size(), 0u);
}

TEST_F(SpineTest, ModelManagerScan)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    rt::ModelManager mgr;
    int count = mgr.scan(assetsDir);

    EXPECT_GT(count, 0);
    EXPECT_TRUE(mgr.isScanned());
    EXPECT_EQ(static_cast<int>(mgr.entries().size()), count);

    // Each entry should have at least one outfit with at least one variant
    for (auto& entry : mgr.entries()) {
        EXPECT_FALSE(entry.name.empty());
        EXPECT_GT(entry.outfits.size(), 0u) << entry.name;
        for (auto& outfit : entry.outfits) {
            EXPECT_FALSE(outfit.name.empty());
            EXPECT_GT(outfit.variants.size(), 0u) << entry.name << "/" << outfit.name;
            for (auto& var : outfit.variants) {
                EXPECT_FALSE(var.skelPath.empty());
                EXPECT_FALSE(var.atlasPath.empty());
                EXPECT_TRUE(fs::exists(var.skelPath)) << var.skelPath;
                EXPECT_TRUE(fs::exists(var.atlasPath)) << var.atlasPath;
            }
        }
    }
}

TEST_F(SpineTest, ModelManagerFindByName)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    rt::ModelManager mgr;
    mgr.scan(assetsDir);

    // Case-insensitive search
    auto* crown = mgr.findByName("Crown");
    if (crown) {
        EXPECT_EQ(crown->name, "Crown");
    }

    auto* crownLower = mgr.findByName("crown");
    if (crownLower) {
        EXPECT_EQ(crownLower->name, "Crown");
    }

    EXPECT_EQ(mgr.findByName("NonexistentCharacterXYZ"), nullptr);
}

TEST_F(SpineTest, ModelManagerCharacterNames)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    rt::ModelManager mgr;
    mgr.scan(assetsDir);

    auto names = mgr.characterNames();
    EXPECT_GT(names.size(), 0u);

    // Names should be sorted
    for (size_t i = 1; i < names.size(); ++i) {
        EXPECT_LE(names[i-1], names[i]) << "Names should be sorted";
    }
}

TEST_F(SpineTest, ModelManagerFindVariant)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    rt::ModelManager mgr;
    mgr.scan(assetsDir);

    // Find default stance
    auto* defVar = mgr.findVariant("Crown", "default", rt::CharacterStance::Default);
    if (defVar) {
        EXPECT_EQ(defVar->stance, rt::CharacterStance::Default);
        EXPECT_FALSE(defVar->skelPath.empty());
    }

    // Find aim stance
    auto* aimVar = mgr.findVariant("Crown", "default", rt::CharacterStance::Aim);
    if (aimVar) {
        EXPECT_EQ(aimVar->stance, rt::CharacterStance::Aim);
    }

    // Nonexistent
    EXPECT_EQ(mgr.findVariant("NonexistentXYZ", "default", rt::CharacterStance::Default), nullptr);
}

TEST_F(SpineTest, ModelManagerMultipleOutfits)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    rt::ModelManager mgr;
    mgr.scan(assetsDir);

    // Crown should have multiple outfits
    auto* crown = mgr.findByName("Crown");
    if (crown) {
        // Just check it scanned correctly — don't assert specific count
        EXPECT_GE(crown->outfits.size(), 1u);
    }
}

TEST_F(SpineTest, ModelManagerScanInvalidDir)
{
    rt::ModelManager mgr;
    int count = mgr.scan("nonexistent_directory");
    EXPECT_EQ(count, 0);
    EXPECT_TRUE(mgr.isScanned());
}

TEST_F(SpineTest, ModelManagerMergesBundledAndUserCharacters)
{
    ScopedCharacterAssets bundled("model_manager_bundled");
    ScopedCharacterAssets user("model_manager_user");
    bundled.addCharacter("Bundled Character");
    user.addCharacter("Downloaded Character");

    rt::ModelManager mgr;
    EXPECT_EQ(mgr.scan(bundled.root.string()), 1);
    EXPECT_EQ(mgr.scanAdditional(user.root.string()), 1);

    EXPECT_TRUE(mgr.isScanned());
    EXPECT_NE(mgr.findByName("Bundled Character"), nullptr);
    EXPECT_NE(mgr.findByName("Downloaded Character"), nullptr);
    EXPECT_EQ(mgr.entries().size(), 2u);
}

TEST_F(SpineTest, ModelManagerLoadsUserCharactersWhenBundledDirectoryIsAbsent)
{
    ScopedCharacterAssets bundled("model_manager_empty_bundled");
    ScopedCharacterAssets user("model_manager_download_only");
    user.addCharacter("Yan");

    rt::ModelManager mgr;
    EXPECT_EQ(mgr.scan(bundled.root.string()), 0);
    EXPECT_TRUE(mgr.isScanned());
    EXPECT_EQ(mgr.scanAdditional(user.root.string()), 1);
    EXPECT_NE(mgr.findByName("Yan"), nullptr);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Integration: ModelManager + SpineEngine
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(SpineTest, IntegrationLoadFromModelManager)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    rt::ModelManager mgr;
    mgr.scan(assetsDir);

    auto names = mgr.characterNames();
    if (names.empty()) GTEST_SKIP() << "No characters found";

    // Load the first character
    auto* entry = mgr.findByName(names[0]);
    ASSERT_NE(entry, nullptr);
    ASSERT_GT(entry->outfits.size(), 0u);
    ASSERT_GT(entry->outfits[0].variants.size(), 0u);

    auto& var = entry->outfits[0].variants[0];

    rt::SpineEngine engine;
    ASSERT_TRUE(engine.loadSkeleton(var.skelPath, var.atlasPath));
    EXPECT_TRUE(engine.isLoaded());

    engine.animation().setBodyAnimation("idle", true);
    engine.update(0.0f);

    auto meshData = engine.extractMeshes();
    EXPECT_GT(meshData.batches.size(), 0u);
}

TEST_F(SpineTest, IntegrationLoadAllCharacters)
{
    if (!hasAssets) GTEST_SKIP() << "No assets directory found";

    rt::ModelManager mgr;
    mgr.scan(assetsDir);

    int loaded = 0;
    int failed = 0;
    int skipped = 0;

    for (auto& entry : mgr.entries()) {
        for (auto& outfit : entry.outfits) {
            for (auto& var : outfit.variants) {
                // Skip v4.0 skeletons — spine-cpp 4.1 correctly rejects them
                auto ver = rt::SpineEngine::detectVersion(var.skelPath);
                if (ver.find("4.0") == 0) {
                    skipped++;
                    continue;
                }

                rt::SpineEngine engine;
                if (engine.loadSkeleton(var.skelPath, var.atlasPath)) {
                    loaded++;
                    // Quick sanity check
                    auto anims = engine.animation().listAnimations();
                    EXPECT_GT(anims.size(), 0u)
                        << entry.name << "/" << outfit.name;
                } else {
                    failed++;
                }
            }
        }
    }

    EXPECT_GT(loaded, 0);
    EXPECT_EQ(failed, 0) << failed << " skeleton(s) failed to load";
    if (skipped > 0) {
        // Not a failure — just informational
        std::cout << "  [INFO] Skipped " << skipped << " v4.0 skeleton(s)\n";
    }
}

#else // !ROUNDTABLE_HAS_SPINE

// If spine-cpp is not available, provide a single test that documents this
TEST(SpineTest, SpineCppNotAvailable)
{
    GTEST_SKIP() << "spine-cpp not available (ROUNDTABLE_HAS_SPINE not defined)";
}

#endif // ROUNDTABLE_HAS_SPINE
