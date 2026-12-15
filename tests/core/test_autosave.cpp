/*
 * test_autosave.cpp — Tests for AutoSave and CrashHandler.
 *
 * Step 29: Auto-save & Crash Recovery
 *
 * Tests cover:
 *   AutoSave:
 *     - Default state and configuration
 *     - Interval setting and timing
 *     - Enable/disable behavior
 *     - tick() timing logic (saves only when interval elapses + project modified)
 *     - saveNow() immediate save
 *     - autoSaveFolder() generation
 *     - hasRecoverableAutoSave() detection
 *     - loadLatestAutoSave() round-trip
 *     - pruneAutoSaves() cleanup
 *     - Statistics tracking
 *     - Status callback invocation
 *     - resetTimer()
 *     - Atomic write (.tmp fallback)
 *
 *   CrashHandler:
 *     - Install / uninstall
 *     - isInstalled() state tracking
 *     - Crash directory configuration
 *     - CrashLog writing
 *     - Path accessors
 *     - Emergency save callback setting
 *     - Previous crash detection
 */

#include <gtest/gtest.h>

#include "project/AutoSave.h"
#include "project/Project.h"
#include "project/ProjectSerializer.h"
#include "CrashHandler.h"
#include "AtomicFile.h"
#include "AppPaths.h"
#include "PathUtils.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace std::chrono_literals;

// ─────────────────────────────────────────────────────────────────────────────
// Helper: temp directory per-test
// ─────────────────────────────────────────────────────────────────────────────

class AutoSaveTest : public ::testing::Test
{
protected:
    fs::path testDir;

    void SetUp() override
    {
        testDir = fs::temp_directory_path() / "rt_test_autosave" /
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();

        // Clean up from any previous failed run
        std::error_code ec;
        fs::remove_all(testDir, ec);
        fs::create_directories(testDir);
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(testDir, ec);
    }

    // Create a project and save it to disk so we have a valid project file.
    std::unique_ptr<rt::Project> createAndSaveProject(const std::string& name = "TestProject")
    {
        auto proj = rt::Project::createNew(name);
        auto path = testDir / rt::utf8ToPath(name + ".rtp");
        proj->setFilePath(path);

        rt::ProjectSerializer ser;
        [[maybe_unused]] bool ok = ser.save(*proj, path);
        proj->setModified(false);
        return proj;
    }
};

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — Default State
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, DefaultState)
{
    rt::AutoSave as;
    EXPECT_TRUE(as.isEnabled());
    EXPECT_EQ(as.project(), nullptr);
    EXPECT_EQ(as.interval(), std::chrono::seconds(std::chrono::minutes(15)));
    EXPECT_EQ(as.status(), rt::AutoSaveStatus::Idle);
    EXPECT_EQ(as.stats().saveCount, 0u);
    EXPECT_EQ(as.stats().failCount, 0u);
}

TEST_F(AutoSaveTest, SetInterval)
{
    rt::AutoSave as;
    as.setInterval(std::chrono::seconds(30));
    EXPECT_EQ(as.interval(), std::chrono::seconds(30));

    as.setInterval(std::chrono::seconds(600));
    EXPECT_EQ(as.interval(), std::chrono::seconds(600));
}

TEST_F(AutoSaveTest, SetEnabled)
{
    rt::AutoSave as;
    EXPECT_TRUE(as.isEnabled());

    as.setEnabled(false);
    EXPECT_FALSE(as.isEnabled());
    EXPECT_EQ(as.status(), rt::AutoSaveStatus::Disabled);

    as.setEnabled(true);
    EXPECT_TRUE(as.isEnabled());
    EXPECT_EQ(as.status(), rt::AutoSaveStatus::Idle);
}

TEST_F(AutoSaveTest, SetProject)
{
    rt::AutoSave as;
    auto proj = rt::Project::createNew("TestProj");
    as.setProject(proj.get());
    EXPECT_EQ(as.project(), proj.get());

    as.setProject(nullptr);
    EXPECT_EQ(as.project(), nullptr);
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — autoSavePath
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, AutoSaveFolderNormal)
{
    auto path = testDir / "my_project.rtp";
    auto folder = rt::AutoSave::autoSaveFolder(path);

    auto expected = fs::weakly_canonical(testDir) / "Roundtable Auto-Save" / "my_project.rtp.recovery";
    EXPECT_EQ(folder, expected);
    EXPECT_EQ(folder, rt::AutoSave::autoSaveFolder(testDir / "." / "my_project.rtp"));
    EXPECT_NE(folder, rt::AutoSave::autoSaveFolder(testDir / "sibling.rtp"));
    const auto nested = testDir / "elsewhere" / "my_project.rtp";
    const auto pending = rt::AutoSave::autoSaveFolder(nested);
    ASSERT_FALSE(pending.empty());
    EXPECT_NE(folder, pending);
    fs::create_directories(nested.parent_path());
    EXPECT_EQ(rt::AutoSave::autoSaveFolder(nested), pending);
}

TEST_F(AutoSaveTest, AutoSaveFolderEmpty)
{
    // An empty path cannot identify a project. Two unsaved sessions need
    // distinct stable folders, even when the UI shows the same name.
    EXPECT_TRUE(rt::AutoSave::autoSaveFolder({}).empty());
    rt::AutoSave first, second;
    auto one = rt::Project::createNew("Untitled");
    auto two = rt::Project::createNew("Untitled");
    first.setProject(one.get());
    second.setProject(two.get());
    const auto folder = first.currentAutoSaveFolder();
    ASSERT_FALSE(folder.empty());
    EXPECT_NE(folder, second.currentAutoSaveFolder());
    ASSERT_FALSE(fs::exists(folder));
    ASSERT_TRUE(first.saveNow());
    EXPECT_EQ(first.currentAutoSaveFolder(), folder);
    EXPECT_TRUE(one->filePath().empty());
    EXPECT_TRUE(rt::AutoSave::listAutoSaves({}).empty());
    EXPECT_FALSE(fs::exists(second.currentAutoSaveFolder()));
    for (const auto& entry : fs::directory_iterator(folder)) {
        ASSERT_EQ(entry.path().extension(), ".rtp");
        fs::remove(entry.path());
    }
    fs::remove(folder);
}

TEST_F(AutoSaveTest, CurrentAutoSaveFolder)
{
    rt::AutoSave as;
    auto proj = createAndSaveProject("MyProject");
    as.setProject(proj.get());

    auto current = as.currentAutoSaveFolder();
    auto expected = rt::AutoSave::autoSaveFolder(proj->filePath());
    EXPECT_EQ(current, expected);
}

TEST_F(AutoSaveTest, CurrentAutoSaveFolderNoProject)
{
    rt::AutoSave as;
    EXPECT_TRUE(as.currentAutoSaveFolder().empty());
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — tick() timing
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, TickReturnsFalseWhenDisabled)
{
    rt::AutoSave as;
    as.setEnabled(false);
    auto proj = createAndSaveProject();
    proj->setModified(true);
    as.setProject(proj.get());
    as.setInterval(std::chrono::seconds(0));

    EXPECT_FALSE(as.tick());
}

TEST_F(AutoSaveTest, TickReturnsFalseWithNoProject)
{
    rt::AutoSave as;
    as.setInterval(std::chrono::seconds(0));
    EXPECT_FALSE(as.tick());
}

TEST_F(AutoSaveTest, TickReturnsFalseWhenNotModified)
{
    rt::AutoSave as;
    auto proj = createAndSaveProject();
    proj->setModified(false); // Not modified
    as.setProject(proj.get());
    as.setInterval(std::chrono::seconds(0));

    // Wait tiny bit to clear interval
    std::this_thread::sleep_for(10ms);
    EXPECT_FALSE(as.tick());
}

TEST_F(AutoSaveTest, TickReturnsFalseBeforeInterval)
{
    rt::AutoSave as;
    auto proj = createAndSaveProject();
    proj->setModified(true);
    as.setProject(proj.get());
    as.setInterval(std::chrono::seconds(3600)); // 1 hour

    EXPECT_FALSE(as.tick()); // Way before interval
}

TEST_F(AutoSaveTest, TickSavesAfterInterval)
{
    rt::AutoSave as;
    auto proj = createAndSaveProject();
    proj->setModified(true);
    as.setProject(proj.get());
    as.setInterval(std::chrono::seconds(0)); // Immediate

    // Need to wait a tiny bit to ensure elapsed time > 0
    std::this_thread::sleep_for(10ms);

    EXPECT_TRUE(as.tick());
    EXPECT_EQ(as.stats().saveCount, 1u);
    EXPECT_EQ(as.status(), rt::AutoSaveStatus::Saved);

    // Verify auto-save folder was created with a file inside
    auto asFolder = as.currentAutoSaveFolder();
    EXPECT_TRUE(fs::exists(asFolder));

    const auto committed = rt::AutoSave::findNewestAutoSave(proj->filePath());
    ASSERT_FALSE(committed.empty());
    EXPECT_EQ(committed.extension(), ".rtp");
    EXPECT_TRUE(fs::is_regular_file(committed));

    // AutoSave delegates the complete staging transaction to the serializer;
    // it must not leave its former second-level .tmp file behind.
    for (const auto& entry : fs::directory_iterator(asFolder)) {
        EXPECT_NE(entry.path().extension(), ".tmp");
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — saveNow()
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, SaveNowSucceeds)
{
    rt::AutoSave as;
    auto proj = createAndSaveProject();
    proj->setModified(true);
    as.setProject(proj.get());

    EXPECT_TRUE(as.saveNow());
    EXPECT_EQ(as.stats().saveCount, 1u);
    EXPECT_EQ(as.status(), rt::AutoSaveStatus::Saved);

    auto asFolder = as.currentAutoSaveFolder();
    EXPECT_TRUE(fs::exists(asFolder));
}

TEST_F(AutoSaveTest, SaveNowFailsWithNoProject)
{
    rt::AutoSave as;
    EXPECT_FALSE(as.saveNow());
}

#ifdef _WIN32
TEST_F(AutoSaveTest, LockedExistingAutoSaveIsNeverReplaced)
{
    rt::AutoSave as;
    auto proj = createAndSaveProject();
    as.setProject(proj.get());

    ASSERT_TRUE(as.saveNow());
    const auto committed = rt::AutoSave::findNewestAutoSave(proj->filePath());
    ASSERT_FALSE(committed.empty());
    const auto originalName = proj->name();
    proj->setName("Second save");

    HANDLE lockedDestination = ::CreateFileW(
        committed.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(lockedDestination, INVALID_HANDLE_VALUE);

    const bool saved = as.saveNow();
    ::CloseHandle(lockedDestination);

    EXPECT_TRUE(saved);
    EXPECT_EQ(as.stats().saveCount, 2u);
    EXPECT_EQ(rt::AutoSave::listAutoSaves(proj->filePath()).size(), 2u);

    rt::ProjectSerializer serializer;
    auto recovered = serializer.load(committed);
    ASSERT_NE(recovered, nullptr);
    EXPECT_EQ(recovered->name(), originalName);
}
#endif

TEST_F(AutoSaveTest, MultipleSavesIncrementCount)
{
    rt::AutoSave as;
    auto proj = createAndSaveProject();
    proj->setModified(true);
    as.setProject(proj.get());

    as.saveNow();
    as.saveNow();
    as.saveNow();

    EXPECT_EQ(as.stats().saveCount, 3u);
    EXPECT_EQ(as.stats().failCount, 0u);
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — Recovery detection
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, HasRecoverableAutoSaveWhenNoneExists)
{
    auto projectPath = testDir / "nonexistent.rtp";
    EXPECT_FALSE(rt::AutoSave::hasRecoverableAutoSave(projectPath));
}

TEST_F(AutoSaveTest, HasRecoverableAutoSaveDetectsNewerFile)
{
    auto proj = createAndSaveProject();
    auto projectPath = proj->filePath();

    // Create auto-save file that is newer
    std::this_thread::sleep_for(50ms); // Ensure different timestamps
    rt::AutoSave as;
    proj->setModified(true);
    as.setProject(proj.get());
    as.saveNow();

    EXPECT_TRUE(rt::AutoSave::hasRecoverableAutoSave(projectPath));
}

TEST_F(AutoSaveTest, RapidSavesAreDistinctAndPruneOnlyTheirOwnProject)
{
    auto first = createAndSaveProject("First");
    auto second = createAndSaveProject("Second");
    first->setName("Same display name");
    second->setName(first->name());
    first->setModified(true);
    rt::AutoSave as;
    as.setProject(second.get());
    ASSERT_TRUE(as.saveNow());
    const auto other = rt::AutoSave::findNewestAutoSave(second->filePath());
    ASSERT_FALSE(other.empty());

    as.setProject(first.get());
    for (uint8_t i = 0; i < 5; ++i) {
        first->setAudioSyncBlob({i});
        ASSERT_TRUE(as.saveNow());
    }
    EXPECT_TRUE(first->isModified());
    const auto folder = as.currentAutoSaveFolder();
    const auto unrelated = folder / "my own project.rtp";
    const auto foreign = folder / other.filename();
    fs::copy_file(other, foreign);
    fs::copy_file(other, unrelated);
    const auto rapid = rt::AutoSave::listAutoSaves(first->filePath());
    ASSERT_EQ(rapid.size(), 5u);

    // A low-resolution filesystem can give all five writes the same mtime.
    for (const auto& file : rapid)
        fs::last_write_time(file.path, rapid[0].time);
    rt::AutoSave::pruneAutoSaves(folder, 3);
    const auto kept = rt::AutoSave::listAutoSaves(first->filePath());
    ASSERT_EQ(kept.size(), 3u);
    rt::ProjectSerializer serializer;
    for (size_t i = 0; i < kept.size(); ++i) {
        auto restored = serializer.load(kept[i].path);
        ASSERT_NE(restored, nullptr);
        ASSERT_EQ(restored->audioSyncBlob().size(), 1u);
        EXPECT_EQ(restored->audioSyncBlob()[0], 4u - i);
    }

    // Even if another file is future-dated, the verified save is protected.
    fs::last_write_time(kept[0].path, kept[0].time + 24h);
    as.setMaxAutoSaves(0);
    EXPECT_EQ(as.maxAutoSaves(), 1u);
    first->setAudioSyncBlob({42});
    ASSERT_TRUE(as.saveNow());
    ASSERT_EQ(rt::AutoSave::listAutoSaves(first->filePath()).size(), 1u);
    auto latest = rt::AutoSave::loadLatestAutoSave(first->filePath());
    ASSERT_NE(latest, nullptr);
    EXPECT_EQ(latest->audioSyncBlob(), first->audioSyncBlob());
    EXPECT_EQ(rt::AutoSave::findNewestAutoSave(second->filePath()), other);
    EXPECT_TRUE(fs::exists(unrelated));
    EXPECT_TRUE(fs::exists(foreign));
    for (const auto& entry : fs::directory_iterator(folder))
        EXPECT_EQ(entry.path().extension(), ".rtp");
}

TEST_F(AutoSaveTest, SharedLegacyBackupsAreManualOnlyAndNeverPruned)
{
    const auto name = rt::pathToUtf8(fs::path(u8"\u7de8\u96c6.v2"));
    auto project = createAndSaveProject(name);
    const auto path = project->filePath();
    const auto folder = rt::AutoSave::autoSaveFolder(path);
    const auto shared = folder.parent_path();
    fs::create_directories(shared);
    const auto matching = shared / rt::utf8ToPath(name + " 2025-01-01 at 12.00.00.rtp");
    const auto similar = shared / rt::utf8ToPath(name + " extra 2025-01-01 at 12.00.00.rtp");
    const auto malformed = shared / rt::utf8ToPath(name + " 2025-01-01 at 12.00.0x.rtp");
    const auto sibling = shared / "unrelated 2025-01-01 at 12.00.00.rtp";
    for (const auto& file : {matching, similar, malformed, sibling})
        fs::copy_file(path, file);

    EXPECT_TRUE(rt::AutoSave::listAutoSaves(path).empty());
    EXPECT_FALSE(rt::AutoSave::hasRecoverableAutoSave(path));
    EXPECT_EQ(rt::AutoSave::loadLatestAutoSave(path), nullptr);
    const auto manual = rt::AutoSave::listAutoSaves(path, true);
    ASSERT_EQ(manual.size(), 1u);
    EXPECT_TRUE(manual.front().legacy);
    EXPECT_EQ(manual.front().path, matching);

    rt::AutoSave as;
    as.setProject(project.get());
    as.setMaxAutoSaves(1);
    ASSERT_TRUE(as.saveNow());
    ASSERT_TRUE(as.saveNow());
    const auto owned = rt::AutoSave::listAutoSaves(path);
    ASSERT_EQ(owned.size(), 1u);
    EXPECT_FALSE(owned.front().legacy);
    EXPECT_NE(rt::pathToUtf8(owned.front().path.filename()).find(name), std::string::npos);
    EXPECT_EQ(rt::AutoSave::listAutoSaves(path, true).size(), 2u);
    rt::AutoSave::pruneAutoSaves(shared, 0);
    for (const auto& file : {matching, similar, malformed, sibling})
        EXPECT_TRUE(fs::exists(file));
}

TEST_F(AutoSaveTest, PartialNewestFallsBackToPriorCopyEvenWhenOriginalWasDeleted)
{
    auto project = createAndSaveProject("Recover");
    const auto path = project->filePath();
    project->setAudioSyncBlob({4, 2});
    rt::AutoSave as;
    as.setProject(project.get());
    ASSERT_TRUE(as.saveNow());
    const auto older = rt::AutoSave::findNewestAutoSave(path);
    ASSERT_FALSE(older.empty());
    const auto partial = rt::AutoSave::makeTimestampedPath(as.currentAutoSaveFolder(), project->name());
    fs::copy_file(older, partial);
    fs::resize_file(partial, fs::file_size(partial) - 10);
    fs::last_write_time(partial, fs::last_write_time(older) + 1h);
    fs::remove(path);
    EXPECT_TRUE(rt::AutoSave::hasRecoverableAutoSave(path));
    EXPECT_EQ(rt::AutoSave::findNewestAutoSave(path), partial);
    EXPECT_EQ(rt::AutoSave::listAutoSaves(path).size(), 2u);
    auto recovered = rt::AutoSave::loadLatestAutoSave(path);
    ASSERT_NE(recovered, nullptr);
    EXPECT_TRUE(recovered->isModified());
    EXPECT_EQ(recovered->filePath(), path);
    EXPECT_EQ(recovered->audioSyncBlob(), project->audioSyncBlob());
    EXPECT_TRUE(fs::exists(partial));
    EXPECT_TRUE(fs::exists(older));
    EXPECT_FALSE(fs::exists(path));
}

TEST_F(AutoSaveTest, FailedStorageLeavesProjectDirtyAndReportsFailure)
{
    auto project = createAndSaveProject();
    project->setModified(true);
    rt::AutoSave as;
    as.setProject(project.get());
    const auto folder = as.currentAutoSaveFolder();
    fs::create_directories(folder.parent_path());
    std::ofstream(folder) << "existing file";
    EXPECT_FALSE(as.saveNow());
    EXPECT_TRUE(project->isModified());
    EXPECT_EQ(as.status(), rt::AutoSaveStatus::Failed);
    EXPECT_EQ(as.stats().failCount, 1u);
    EXPECT_TRUE(fs::is_regular_file(folder));
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — loadAutoSave round-trip
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, LoadAutoSaveRoundTrip)
{
    auto proj = createAndSaveProject("RoundTrip");
    proj->setModified(true);
    auto projectPath = proj->filePath();

    // Auto-save the project
    rt::AutoSave as;
    as.setProject(proj.get());
    EXPECT_TRUE(as.saveNow());

    // Load from auto-save
    auto recovered = rt::AutoSave::loadLatestAutoSave(projectPath);
    ASSERT_NE(recovered, nullptr);
    // Should have the original project path, not the autosave path
    EXPECT_EQ(recovered->filePath(), projectPath);
    // Should be marked as modified (since it's a recovery)
    EXPECT_TRUE(recovered->isModified());
}

TEST_F(AutoSaveTest, LoadAutoSaveNonExistent)
{
    auto projectPath = testDir / "nonexistent.rtp";
    auto recovered = rt::AutoSave::loadLatestAutoSave(projectPath);
    EXPECT_EQ(recovered, nullptr);
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — folder and pruning
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, MakeTimestampedPath)
{
    auto folder = testDir / "Roundtable Auto-Save";
    auto path = rt::AutoSave::makeTimestampedPath(folder, "MyProject");
    EXPECT_NE(rt::pathToUtf8(path.filename()).find("MyProject"), std::string::npos);
    EXPECT_EQ(path.extension(), ".rtp");
    EXPECT_EQ(path.parent_path(), folder);
    const auto next = rt::AutoSave::makeTimestampedPath(folder, "MyProject");
    EXPECT_NE(path, next);
    const auto unsafe = rt::AutoSave::makeTimestampedPath(folder, "../one/../../two\\name:*");
    EXPECT_EQ(unsafe.parent_path(), folder);
}

TEST_F(AutoSaveTest, FindNewestAutoSaveEmpty)
{
    auto projectPath = testDir / "nonexistent.rtp";
    auto newest = rt::AutoSave::findNewestAutoSave(projectPath);
    EXPECT_TRUE(newest.empty());
}

TEST_F(AutoSaveTest, MaxAutoSavesConfig)
{
    rt::AutoSave as;
    EXPECT_EQ(as.maxAutoSaves(), 20u);
    as.setMaxAutoSaves(5);
    EXPECT_EQ(as.maxAutoSaves(), 5u);
}

TEST_F(AutoSaveTest, SaveNowCreatesAutoSaveFolder)
{
    auto proj = createAndSaveProject();
    proj->setModified(true);

    rt::AutoSave as;
    as.setProject(proj.get());
    as.saveNow();

    auto folder = as.currentAutoSaveFolder();
    EXPECT_TRUE(fs::exists(folder));

    // Verify at least one file in the folder
    int count = 0;
    for (auto& entry : fs::directory_iterator(folder)) {
        if (entry.is_regular_file()) ++count;
    }
    EXPECT_GE(count, 1);
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — Status callback
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, StatusCallbackOnSuccess)
{
    rt::AutoSave as;
    auto proj = createAndSaveProject();
    proj->setModified(true);
    as.setProject(proj.get());

    rt::AutoSaveStatus cbStatus{rt::AutoSaveStatus::Idle};
    std::string cbMessage;
    as.setStatusCallback([&](rt::AutoSaveStatus s, const std::string& msg) {
        cbStatus = s;
        cbMessage = msg;
    });

    as.saveNow();

    EXPECT_EQ(cbStatus, rt::AutoSaveStatus::Saved);
    EXPECT_FALSE(cbMessage.empty());
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — Statistics
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, StatsInitialState)
{
    rt::AutoSave as;
    auto stats = as.stats();
    EXPECT_EQ(stats.saveCount, 0u);
    EXPECT_EQ(stats.failCount, 0u);
    EXPECT_EQ(stats.status, rt::AutoSaveStatus::Idle);
}

TEST_F(AutoSaveTest, StatsAfterSuccessfulSave)
{
    rt::AutoSave as;
    auto proj = createAndSaveProject();
    proj->setModified(true);
    as.setProject(proj.get());
    as.saveNow();

    auto stats = as.stats();
    EXPECT_EQ(stats.saveCount, 1u);
    EXPECT_EQ(stats.failCount, 0u);
    EXPECT_EQ(stats.status, rt::AutoSaveStatus::Saved);
    EXPECT_NE(stats.lastSaveTime, rt::AutoSave::TimePoint{});
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — timeUntilNextSave
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, TimeUntilNextSaveWhenDisabled)
{
    rt::AutoSave as;
    as.setEnabled(false);
    EXPECT_EQ(as.timeUntilNextSave(), rt::AutoSave::Duration::max());
}

TEST_F(AutoSaveTest, TimeUntilNextSaveDecreasing)
{
    rt::AutoSave as;
    as.setInterval(std::chrono::seconds(10));
    as.resetTimer();

    auto time1 = as.timeUntilNextSave();
    EXPECT_GT(time1.count(), 0);
    EXPECT_LE(time1.count(), 10);
}

TEST_F(AutoSaveTest, TimeUntilNextSaveZeroWhenDue)
{
    rt::AutoSave as;
    as.setInterval(std::chrono::seconds(0));
    std::this_thread::sleep_for(10ms);

    EXPECT_EQ(as.timeUntilNextSave(), rt::AutoSave::Duration::zero());
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — resetTimer
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, ResetTimerPostponesAutoSave)
{
    rt::AutoSave as;
    as.setInterval(std::chrono::seconds(10));

    // After reset, should be close to full interval
    as.resetTimer();
    auto time = as.timeUntilNextSave();
    EXPECT_GT(time.count(), 5);
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — edge cases
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, TickDoesNotSaveWhenAlreadySavedRecently)
{
    rt::AutoSave as;
    as.setInterval(std::chrono::seconds(3600)); // 1 hour
    auto proj = createAndSaveProject();
    proj->setModified(true);
    as.setProject(proj.get());

    // First tick should not save (interval hasn't elapsed)
    EXPECT_FALSE(as.tick());

    // Second tick also shouldn't
    EXPECT_FALSE(as.tick());

    EXPECT_EQ(as.stats().saveCount, 0u);
}

TEST_F(AutoSaveTest, SaveNowWorksEvenWhenProjectNotModified)
{
    rt::AutoSave as;
    auto proj = createAndSaveProject();
    proj->setModified(false); // Explicitly not modified
    as.setProject(proj.get());

    // saveNow() should still work (it's an explicit save request)
    EXPECT_TRUE(as.saveNow());
    EXPECT_EQ(as.stats().saveCount, 1u);
}

TEST_F(AutoSaveTest, SwitchProjectResetsTimer)
{
    rt::AutoSave as;
    as.setInterval(std::chrono::seconds(0));

    auto proj1 = createAndSaveProject("Proj1");
    proj1->setModified(true);
    as.setProject(proj1.get());

    std::this_thread::sleep_for(10ms);
    as.tick(); // Should save proj1

    auto proj2 = createAndSaveProject("Proj2");
    proj2->setModified(true);
    as.setProject(proj2.get()); // Timer resets

    // With interval 0, sleeping briefly should allow next tick
    std::this_thread::sleep_for(10ms);
    EXPECT_TRUE(as.tick()); // Should save proj2
    EXPECT_EQ(as.stats().saveCount, 2u);
}

// ═════════════════════════════════════════════════════════════════════════════
// CrashHandler — Install / Uninstall
// ═════════════════════════════════════════════════════════════════════════════

class CrashHandlerTest : public ::testing::Test
{
protected:
    fs::path crashDir;

    void SetUp() override
    {
        crashDir = fs::temp_directory_path() / "rt_test_crash" /
                   ::testing::UnitTest::GetInstance()->current_test_info()->name();

        std::error_code ec;
        fs::remove_all(crashDir, ec);
        fs::create_directories(crashDir);

        // Ensure uninstalled before each test
        if (rt::CrashHandler::isInstalled()) {
            rt::CrashHandler::uninstall();
        }
    }

    void TearDown() override
    {
        if (rt::CrashHandler::isInstalled()) {
            rt::CrashHandler::uninstall();
        }
        std::error_code ec;
        fs::remove_all(crashDir, ec);
    }
};

// Dumps used to pile up forever (34 dumps / 3.4 GB in logs/). Installing
// keeps the newest few crash_*.dmp files and touches nothing else.
TEST_F(CrashHandlerTest, InstallKeepsOnlyTheNewestCrashDumps)
{
    namespace fs = std::filesystem;
    const fs::path dir = crashDir / "prune";
    fs::create_directories(dir);
    const auto now = fs::file_time_type::clock::now();
    constexpr int kDumps = static_cast<int>(rt::CrashHandler::kKeptCrashDumps) + 3;
    for (int i = 0; i < kDumps; ++i) {
        const fs::path dump = dir / ("crash_2026010" + std::to_string(i) + "_000000.dmp");
        std::ofstream(dump) << "dump";
        fs::last_write_time(dump, now - std::chrono::hours(kDumps - i));   // i = newer
    }
    std::ofstream(dir / "crash_log.txt") << "log";
    std::ofstream(dir / "notes.dmp") << "not a crash dump";

    rt::CrashHandler::install(dir);
    rt::CrashHandler::uninstall();

    int dumpsLeft = 0;
    for (const auto& entry : fs::directory_iterator(dir))
        if (entry.path().filename().string().rfind("crash_2026", 0) == 0) ++dumpsLeft;
    EXPECT_EQ(dumpsLeft, static_cast<int>(rt::CrashHandler::kKeptCrashDumps));
    for (int i = kDumps - static_cast<int>(rt::CrashHandler::kKeptCrashDumps); i < kDumps; ++i)
        EXPECT_TRUE(fs::exists(dir / ("crash_2026010" + std::to_string(i) + "_000000.dmp")))
            << "newest dump " << i;
    EXPECT_TRUE(fs::exists(dir / "crash_log.txt"));
    EXPECT_TRUE(fs::exists(dir / "notes.dmp"));
}

// Dumps keep only the executable's own data segments: the CUDA/Qt/FFmpeg
// DLLs' globals made every crash dump ~174 MB.
TEST_F(CrashHandlerTest, DumpIsWrittenAndStaysSmall)
{
#ifdef _WIN32
    const fs::path dump = crashDir / "self.dmp";
    ASSERT_TRUE(rt::CrashHandler::writeDump(dump));
    ASSERT_TRUE(fs::exists(dump));
    const auto bytes = fs::file_size(dump);
    EXPECT_GT(bytes, 16u * 1024u);                  // a real dump, not an empty file
    EXPECT_LT(bytes, 64ull * 1024ull * 1024ull);    // no third-party data segments
#else
    GTEST_SKIP() << "minidumps are Windows-only";
#endif
}

TEST_F(CrashHandlerTest, InitiallyNotInstalled)
{
    EXPECT_FALSE(rt::CrashHandler::isInstalled());
}

TEST_F(CrashHandlerTest, InstallAndUninstall)
{
    rt::CrashHandler::install(crashDir);
    EXPECT_TRUE(rt::CrashHandler::isInstalled());

    rt::CrashHandler::uninstall();
    EXPECT_FALSE(rt::CrashHandler::isInstalled());
}

TEST_F(CrashHandlerTest, DoubleInstallIsNoop)
{
    rt::CrashHandler::install(crashDir);
    EXPECT_TRUE(rt::CrashHandler::isInstalled());

    // Second install should just warn, not crash
    rt::CrashHandler::install(crashDir);
    EXPECT_TRUE(rt::CrashHandler::isInstalled());

    rt::CrashHandler::uninstall();
}

TEST_F(CrashHandlerTest, DoubleUninstallIsNoop)
{
    rt::CrashHandler::install(crashDir);
    rt::CrashHandler::uninstall();
    EXPECT_FALSE(rt::CrashHandler::isInstalled());

    // Second uninstall should be no-op
    rt::CrashHandler::uninstall();
    EXPECT_FALSE(rt::CrashHandler::isInstalled());
}

TEST_F(CrashHandlerTest, SetCrashDirectory)
{
    rt::CrashHandler::install(crashDir);
    EXPECT_EQ(rt::CrashHandler::crashDirectory(), crashDir);

    auto newDir = crashDir / "subdir";
    rt::CrashHandler::setCrashDirectory(newDir);
    EXPECT_EQ(rt::CrashHandler::crashDirectory(), newDir);
    EXPECT_TRUE(fs::exists(newDir));

    rt::CrashHandler::uninstall();
}

// ═════════════════════════════════════════════════════════════════════════════
// CrashHandler — Crash log
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(CrashHandlerTest, WriteCrashLog)
{
    rt::CrashHandler::install(crashDir);
    rt::CrashHandler::writeCrashLog("Test crash message 1");
    rt::CrashHandler::writeCrashLog("Test crash message 2");

    auto logPath = rt::CrashHandler::crashLogPath();
    EXPECT_TRUE(fs::exists(logPath));

    // Read and verify content
    std::ifstream ifs(logPath);
    std::string content((std::istreambuf_iterator<char>(ifs)),
                         std::istreambuf_iterator<char>());

    EXPECT_TRUE(content.find("Test crash message 1") != std::string::npos);
    EXPECT_TRUE(content.find("Test crash message 2") != std::string::npos);

    rt::CrashHandler::uninstall();
}

// ═════════════════════════════════════════════════════════════════════════════
// CrashHandler — Path accessors
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(CrashHandlerTest, NextDumpPath)
{
    rt::CrashHandler::install(crashDir);
    auto path = rt::CrashHandler::nextDumpPath();
    EXPECT_FALSE(path.empty());
    EXPECT_TRUE(path.string().find("crash_") != std::string::npos);
    EXPECT_TRUE(path.extension() == ".dmp");
    rt::CrashHandler::uninstall();
}

TEST_F(CrashHandlerTest, CrashLogPath)
{
    rt::CrashHandler::install(crashDir);
    auto path = rt::CrashHandler::crashLogPath();
    EXPECT_FALSE(path.empty());
    EXPECT_TRUE(path.filename() == "crash_log.txt");
    rt::CrashHandler::uninstall();
}

// ═════════════════════════════════════════════════════════════════════════════
// CrashHandler — Emergency save callback
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(CrashHandlerTest, SetEmergencySaveCallback)
{
    rt::CrashHandler::install(crashDir);

    bool callbackSet = false;
    rt::CrashHandler::setEmergencySaveCallback([&] {
        callbackSet = true;
    });

    // We can't easily trigger a real crash in a test,
    // but we can verify the callback is accepted without error.
    // The callback would be invoked during an actual crash.
    EXPECT_TRUE(rt::CrashHandler::isInstalled());

    rt::CrashHandler::uninstall();
}

TEST_F(CrashHandlerTest, SetPostCrashCallback)
{
    rt::CrashHandler::install(crashDir);

    rt::CrashHandler::setPostCrashCallback([](const rt::CrashInfo& info) {
        // Would be called after crash dump is written
        (void)info;
    });

    EXPECT_TRUE(rt::CrashHandler::isInstalled());
    rt::CrashHandler::uninstall();
}

// ═════════════════════════════════════════════════════════════════════════════
// CrashHandler — CrashInfo struct
// ═════════════════════════════════════════════════════════════════════════════

TEST(CrashInfoTest, DefaultConstruction)
{
    rt::CrashInfo info;
    EXPECT_TRUE(info.summary.empty());
    EXPECT_TRUE(info.stackTrace.empty());
    EXPECT_EQ(info.exceptionCode, 0u);
    EXPECT_EQ(info.exceptionAddress, nullptr);
    EXPECT_TRUE(info.dumpFilePath.empty());
    EXPECT_TRUE(info.logFilePath.empty());
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSave — Integration with CrashHandler
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(AutoSaveTest, EmergencySaveCallbackIntegration)
{
    // Verify that AutoSave::saveNow can be used as a crash handler callback
    rt::AutoSave as;
    auto proj = createAndSaveProject("CrashTest");
    proj->setModified(true);
    as.setProject(proj.get());

    // Simulate what App would do: wire AutoSave::saveNow to CrashHandler
    bool saved = false;
    auto emergencySave = [&as, &saved]() {
        saved = as.saveNow();
    };

    emergencySave(); // Simulate crash-time call

    EXPECT_TRUE(saved);
    EXPECT_TRUE(fs::exists(as.currentAutoSaveFolder()));
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSaveStatus enum
// ═════════════════════════════════════════════════════════════════════════════

TEST(AutoSaveStatusTest, EnumValues)
{
    // Ensure all enum values are distinct
    EXPECT_NE(rt::AutoSaveStatus::Idle,     rt::AutoSaveStatus::Saving);
    EXPECT_NE(rt::AutoSaveStatus::Saving,   rt::AutoSaveStatus::Saved);
    EXPECT_NE(rt::AutoSaveStatus::Saved,    rt::AutoSaveStatus::Failed);
    EXPECT_NE(rt::AutoSaveStatus::Failed,   rt::AutoSaveStatus::Disabled);
}

// ═════════════════════════════════════════════════════════════════════════════
// AutoSaveStats struct
// ═════════════════════════════════════════════════════════════════════════════

TEST(AutoSaveStatsTest, DefaultConstruction)
{
    rt::AutoSaveStats stats;
    EXPECT_EQ(stats.saveCount, 0u);
    EXPECT_EQ(stats.failCount, 0u);
    EXPECT_EQ(stats.status, rt::AutoSaveStatus::Idle);
}

// Settings/preset files used to be rewritten in place: a crash or full disk
// mid-write left them empty. writeFileAtomically swaps in a complete file.
TEST(AtomicFileTest, WritesReplacesAndNeverLeavesPartialFiles)
{
    const fs::path dir = fs::temp_directory_path() / "rt_test_atomic_file";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path file = dir / "settings.json";
    auto read = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };

    ASSERT_TRUE(rt::writeFileAtomically(file, R"({"a":1})"));
    EXPECT_EQ(read(file), R"({"a":1})");

    ASSERT_TRUE(rt::writeFileAtomically(file, R"({"a":2,"b":[1,2,3]})"));
    EXPECT_EQ(read(file), R"({"a":2,"b":[1,2,3]})");
    EXPECT_FALSE(fs::exists(dir / "settings.json.tmp"));

    // Unwritable target (its directory is missing): fails, nothing left behind.
    const fs::path missing = dir / "no-such-dir" / "x.json";
    EXPECT_FALSE(rt::writeFileAtomically(missing, "data"));
    EXPECT_FALSE(fs::exists(missing));
    EXPECT_EQ(read(file), R"({"a":2,"b":[1,2,3]})");

    fs::remove_all(dir, ec);
}

// Four features each searched for ffmpeg differently (one only at a path
// compiled in on the build machine). They now share this lookup; the build
// copies ffmpeg beside the executable, as the installer does.
TEST(AppPathsTest, FindsTheBundledFfmpeg)
{
    const fs::path ffmpeg = rt::AppPaths::ffmpegExecutable();
    ASSERT_FALSE(ffmpeg.empty());
    EXPECT_TRUE(fs::is_regular_file(ffmpeg));
    EXPECT_EQ(ffmpeg.stem(), fs::path("ffmpeg"));
}

// Voice / transcription tool paths are compiled in as absolute source-tree
// paths; at run time they resolve against the app root so they survive the
// repo moving (or a runtime placed beside an installed app).
TEST(AppPathsTest, RelocatedToolPathResolvesAgainstTheAppRoot)
{
    const std::string inTree = std::string(ROUNDTABLE_SOURCE_DIR) + "/CMakeLists.txt";
    const fs::path resolved = rt::utf8ToPath(rt::AppPaths::relocatedToolPath(inTree));
    EXPECT_TRUE(fs::is_regular_file(resolved));
    EXPECT_EQ(resolved.filename(), fs::path("CMakeLists.txt"));
    EXPECT_EQ(resolved.parent_path().lexically_normal(),
              rt::AppPaths::root().lexically_normal());

    // Nothing there under the root: the compiled path is kept as is.
    const std::string missing = std::string(ROUNDTABLE_SOURCE_DIR) + "/no/such/tool.exe";
    EXPECT_EQ(rt::AppPaths::relocatedToolPath(missing), missing);
    // Outside the source tree: untouched.
    EXPECT_EQ(rt::AppPaths::relocatedToolPath("C:/elsewhere/python.exe"),
              "C:/elsewhere/python.exe");
}
