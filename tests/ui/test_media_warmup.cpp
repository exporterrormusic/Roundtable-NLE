/*
 * test_media_warmup.cpp — MediaWarmupController with a real MediaPool.
 *
 * A warm-up opens the timeline's media on worker threads, reports
 * progress on the UI thread, then reports "warmed" (current batch) and
 * "finished" (no batch left). A cancelled batch still finishes, but is
 * not reported as warmed.
 */

#include <gtest/gtest.h>

#include "../gpu/IndexedVideoFixture.h"

#include "cache/FrameCache.h"
#include "cache/DiskFrameCache.h"
#include <QTemporaryDir>
#include "panels/timeline/MediaWarmupController.h"
#include "playback/MediaPool.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/VideoClip.h"

#include <QApplication>

#include <chrono>
#include <filesystem>
#include <memory>
#include <thread>
#include <utility>

#ifdef ROUNDTABLE_HAS_FFMPEG
namespace {

void ensureApp()
{
    static int argc = 1;
    static const char* argv[] = {"test_media_warmup"};
    if (!QApplication::instance())
        new QApplication(argc, const_cast<char**>(argv));
}

class MediaWarmupTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ensureApp();
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        m_path = std::filesystem::temp_directory_path() /
            (std::string("rt_media_warmup_") + info->name() + ".mp4");
        if (!rt_test::writeIndexedVideo(m_path.string()))
            GTEST_SKIP() << "no MPEG-4 encoder in this FFmpeg";
        m_cache = std::make_shared<rt::FrameCache>(64ull * 1024 * 1024);
        m_pool = std::make_unique<rt::MediaPool>(m_cache);
        m_pool->setProjectFps(rt_test::kFps);

        rt::Track* v1 = m_timeline.addVideoTrack("V1");
        auto clip = std::make_unique<rt::VideoClip>();
        clip->setMediaPath(m_path.string());
        clip->setDuration(48000);
        v1->addClip(std::move(clip));

        m_warmup = std::make_unique<rt::MediaWarmupController>(rt::MediaWarmupController::Config{
            /*timeline=*/  [this] { return &m_timeline; },
            /*mediaPool=*/ [this] { return m_pool.get(); },
            /*canWarm=*/   [] { return true; },
            /*destroying=*/[] { return false; },
            /*invalidateCompositeCache=*/[] {},
            /*progress=*/  [this](int done, int total) { m_progress = {done, total}; },
            /*warmed=*/    [this] { ++m_warmed; },
            /*finished=*/  [this] { ++m_finished; },
        });
    }

    void TearDown() override
    {
        if (m_warmup) m_warmup->cancelAndJoin();
        m_warmup.reset();
        m_pool.reset();
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
    }

    bool pumpUntilFinished()
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (m_finished == 0) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }

    std::filesystem::path m_path;
    std::shared_ptr<rt::FrameCache> m_cache;
    std::unique_ptr<rt::MediaPool> m_pool;
    rt::Timeline m_timeline;
    std::unique_ptr<rt::MediaWarmupController> m_warmup;
    std::pair<int, int> m_progress{0, 0};
    int m_warmed{0};
    int m_finished{0};
};

TEST_F(MediaWarmupTest, AWarmUpOpensTheMediaAndReportsWhenDone)
{
    m_warmup->start();
    EXPECT_TRUE(m_warmup->isActive());
    ASSERT_TRUE(pumpUntilFinished());

    EXPECT_EQ(m_progress, (std::pair<int, int>{1, 1}));
    EXPECT_EQ(m_warmed, 1);
    EXPECT_EQ(m_finished, 1);
    EXPECT_FALSE(m_warmup->isActive());
    EXPECT_NE(m_pool->getInfo(m_pool->open(m_path.string())), nullptr);
}

TEST_F(MediaWarmupTest, ACancelledWarmUpFinishesWithoutReportingWarmed)
{
    m_warmup->start();
    m_warmup->cancelAndJoin();
    ASSERT_TRUE(pumpUntilFinished());

    EXPECT_EQ(m_warmed, 0);
    EXPECT_EQ(m_finished, 1);
    EXPECT_FALSE(m_warmup->isActive());
}

TEST_F(MediaWarmupTest, AnEmptyTimelineStartsNothing)
{
    rt::Timeline empty;
    rt::MediaWarmupController warmup({
        [&] { return &empty; },
        [this] { return m_pool.get(); },
        [] { return true; },
        [] { return false; },
        [] {},
        [](int, int) {},
        [] {},
        [this] { ++m_finished; },
    });
    warmup.start();
    EXPECT_FALSE(warmup.isActive());
    QApplication::processEvents();
    EXPECT_EQ(m_finished, 0);
}

TEST_F(MediaWarmupTest, BoundaryPrefetchStartsAtZero)
{
    using namespace std::chrono_literals;
    const auto handle = m_pool->open(m_path);
    ASSERT_NE(handle, rt::InvalidMedia);
    m_pool->schedulePrefetch(handle, -1, 2, true, rt::ResolutionTier::Full);
    for (int i = 0; i < 1000 && !m_cache->contains(handle, 0, rt::ResolutionTier::Full); ++i)
        std::this_thread::sleep_for(5ms);
    EXPECT_TRUE(m_cache->contains(handle, 0, rt::ResolutionTier::Full));
    EXPECT_FALSE(m_cache->contains(handle, -1, rt::ResolutionTier::Full));
}

TEST_F(MediaWarmupTest, AFramePastAShortPlanIsQueuedAtOnce)
{
    const auto handle = m_pool->open(m_path);
    ASSERT_NE(handle, rt::InvalidMedia);
    const auto queued = [&] { return m_pool->m_perf.prefetchScheduled.load(); };
    // A cut asks for a few pictures only.
    m_pool->schedulePrefetch(handle, 0, 3, true, rt::ResolutionTier::Full);
    const auto planned = queued();
    EXPECT_EQ(planned, 3u);
    // The next one is among them. The cooldown keeps playback, which asks
    // again for every frame, from planning anew each time.
    m_pool->schedulePrefetch(handle, 1, 16, true, rt::ResolutionTier::Full);
    EXPECT_EQ(queued(), planned);
    // This one isn't, so it can't wait for the cooldown.
    m_pool->schedulePrefetch(handle, 12, 16, true, rt::ResolutionTier::Full);
    EXPECT_GT(queued(), planned);
}

TEST_F(MediaWarmupTest, LiveReloadRebindsDiskAndMetadataEvenWithSameMtime)
{
    using namespace std::chrono_literals;
    QTemporaryDir scratch;
    ASSERT_TRUE(scratch.isValid());
    auto disk = std::make_shared<rt::DiskFrameCache>(scratch.path().toStdWString());
    m_pool->setDiskCache(disk);
    const auto handle = m_pool->open(m_path);
    const auto before = m_pool->getInfo(handle);
    ASSERT_TRUE(before);
    ASSERT_TRUE(m_pool->getFrame(handle, 0, rt::ResolutionTier::Full, true));
    ASSERT_EQ(m_pool->invalidatePath(m_path, false), handle);
    EXPECT_FALSE(m_cache->contains(handle, 0, rt::ResolutionTier::Full));
    auto next = m_pool->getFrame(handle, 0, rt::ResolutionTier::Full, true);
    ASSERT_TRUE(next);
    const auto after = m_pool->getInfo(handle);
    ASSERT_TRUE(after);
    EXPECT_NE(before.get(), after.get());
    EXPECT_EQ(before->width, after->width);
    for (int i = 0; i < 500 && !disk->contains(handle, 0, rt::ResolutionTier::Full); ++i)
        std::this_thread::sleep_for(5ms);
    const auto cached = disk->get(handle, 0);
    ASSERT_TRUE(cached);
    EXPECT_EQ(next->pixels, cached->pixels);
    m_pool->closeAll();
    m_pool->setDiskCache(nullptr);
}

TEST_F(MediaWarmupTest, OnlyScrubbedPicturesThatAreSlowToDecodeGoToDisk)
{
    using namespace std::chrono_literals;
    QTemporaryDir scratch;
    ASSERT_TRUE(scratch.isValid());
    const auto proRes = scratch.filePath("prores.mov").toStdString();
    ASSERT_TRUE(rt_test::writeIndexedVideo(proRes, {.proRes = AV_PIX_FMT_YUV422P10LE, .frames = 20}));
    auto disk = std::make_shared<rt::DiskFrameCache>(scratch.path().toStdWString());
    m_pool->setDiskCache(disk);
    constexpr auto full = rt::ResolutionTier::Full;

    const auto intra = m_pool->open(proRes);
    ASSERT_TRUE(m_pool->getFrame(intra, 4, full, true));
    const auto longGop = m_pool->open(m_path);
    m_pool->schedulePrefetch(longGop, 60, 4, true, full);   // playback
    for (int i = 0; i < 1000 && !m_cache->contains(longGop, 60, full); ++i)
        std::this_thread::sleep_for(5ms);
    ASSERT_TRUE(m_cache->contains(longGop, 60, full));
    // The writer works in order: this one comes last.
    ASSERT_TRUE(m_pool->getFrame(longGop, 20, full, true));
    for (int i = 0; i < 1000 && !disk->contains(longGop, 20, full); ++i)
        std::this_thread::sleep_for(5ms);
    EXPECT_TRUE(disk->contains(longGop, 20, full));
    EXPECT_FALSE(disk->contains(intra, 4, full));
    EXPECT_FALSE(disk->contains(longGop, 60, full));
    m_pool->closeAll();
    m_pool->setDiskCache(nullptr);
}

TEST_F(MediaWarmupTest, StreamMetadataSurvivesPoolCloseAndNewRevision)
{
    const auto handle = m_pool->open(m_path);
    const auto held = m_pool->getInfo(handle);
    ASSERT_TRUE(held);
    const auto width = held->width;
    ASSERT_GT(width, 0u);
    m_pool->closeAll();
    EXPECT_FALSE(m_pool->getInfo(handle));
    const auto reopened = m_pool->getInfo(m_pool->open(m_path));
    ASSERT_TRUE(reopened);
    EXPECT_NE(held.get(), reopened.get());
    EXPECT_EQ(held->width, width);
    EXPECT_EQ(reopened->width, width);
}

} // namespace
#endif
