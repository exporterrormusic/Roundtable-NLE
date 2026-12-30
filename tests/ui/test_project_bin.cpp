/*
 * test_project_bin.cpp — Tests for Step 16: Project Bin
 *
 * Tests ThumbnailGenerator, ThumbnailGrid, and ProjectBin.
 */

#include <gtest/gtest.h>

#include "decode/ThumbnailGenerator.h"
#include "widgets/ThumbnailGrid.h"
#include <QMenu>
#include <QTimer>
#include "panels/project/ProjectBin.h"
#include "widgets/MediaDragTreeWidget.h"
#include "command/CommandStack.h"
#include "project/Project.h"
#include "playback/MediaPool.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/SequenceClip.h"
#include "cache/FrameCache.h"
#include "../gpu/IndexedVideoFixture.h"

#include <QApplication>
#include <QColor>
#include <QImage>
#include <QMouseEvent>
#include <QSignalSpy>
#include <QTabBar>
#include <QLineEdit>
#include <QSlider>
#include <QTest>
#include <QTemporaryDir>
#include <QTreeWidgetItemIterator>
#include <QElapsedTimer>
#include <fstream>

#include <filesystem>
#include <thread>
#include <atomic>
#include <chrono>

namespace fs = std::filesystem;

// ═══════════════════════════════════════════════════════════════════════════
//  QApplication fixture
// ═══════════════════════════════════════════════════════════════════════════

static int    s_argc = 1;
static char   s_arg0[] = "test_project_bin";
static char*  s_argv[] = { s_arg0, nullptr };

class ProjectBinTestEnv : public ::testing::Environment
{
public:
    void SetUp() override
    {
        if (!QApplication::instance())
            m_app = new QApplication(s_argc, s_argv);
    }
    void TearDown() override { /* QApplication lasts until process exit */ }
private:
    QApplication* m_app{nullptr};
};

static auto* g_env = ::testing::AddGlobalTestEnvironment(new ProjectBinTestEnv);

// ═══════════════════════════════════════════════════════════════════════════
//  MediaType detection tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(ThumbnailMediaType, DetectsVideoExtensions)
{
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("clip.mp4"),  rt::MediaType::Video);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("clip.MKV"),  rt::MediaType::Video);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("clip.avi"),  rt::MediaType::Video);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("demo.mov"),  rt::MediaType::Video);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("test.webm"), rt::MediaType::Video);
}

TEST(ThumbnailMediaType, DetectsImageExtensions)
{
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("photo.png"),  rt::MediaType::Image);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("photo.JPG"),  rt::MediaType::Image);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("photo.jpeg"), rt::MediaType::Image);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("photo.bmp"),  rt::MediaType::Image);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("photo.tga"),  rt::MediaType::Image);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("photo.webp"), rt::MediaType::Image);
}

TEST(ThumbnailMediaType, DetectsAudioExtensions)
{
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("track.wav"),  rt::MediaType::Audio);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("track.MP3"),  rt::MediaType::Audio);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("track.flac"), rt::MediaType::Audio);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("track.ogg"),  rt::MediaType::Audio);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("track.aac"),  rt::MediaType::Audio);
}

TEST(ThumbnailMediaType, DetectsSpineExtensions)
{
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("char.skel"),  rt::MediaType::Spine);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("char.atlas"), rt::MediaType::Spine);
}

TEST(ThumbnailMediaType, DetectsUnknownExtensions)
{
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("file.xyz"),   rt::MediaType::Unknown);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("readme.txt"), rt::MediaType::Unknown);
    EXPECT_EQ(rt::ThumbnailGenerator::detectMediaType("data.bin"),   rt::MediaType::Unknown);
}

// ═══════════════════════════════════════════════════════════════════════════
//  Extension helper tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(ThumbnailExtensions, VideoExtensions)
{
    EXPECT_TRUE(rt::ThumbnailGenerator::isVideoExtension(".mp4"));
    EXPECT_TRUE(rt::ThumbnailGenerator::isVideoExtension(".mkv"));
    EXPECT_FALSE(rt::ThumbnailGenerator::isVideoExtension(".png"));
    EXPECT_FALSE(rt::ThumbnailGenerator::isVideoExtension(".wav"));
    EXPECT_FALSE(rt::ThumbnailGenerator::isVideoExtension("mp4")); // no dot
}

TEST(ThumbnailExtensions, ImageExtensions)
{
    EXPECT_TRUE(rt::ThumbnailGenerator::isImageExtension(".png"));
    EXPECT_TRUE(rt::ThumbnailGenerator::isImageExtension(".jpg"));
    EXPECT_TRUE(rt::ThumbnailGenerator::isImageExtension(".webp"));
    EXPECT_FALSE(rt::ThumbnailGenerator::isImageExtension(".mp4"));
    EXPECT_FALSE(rt::ThumbnailGenerator::isImageExtension(".wav"));
}

TEST(ThumbnailExtensions, AudioExtensions)
{
    EXPECT_TRUE(rt::ThumbnailGenerator::isAudioExtension(".wav"));
    EXPECT_TRUE(rt::ThumbnailGenerator::isAudioExtension(".mp3"));
    EXPECT_TRUE(rt::ThumbnailGenerator::isAudioExtension(".flac"));
    EXPECT_FALSE(rt::ThumbnailGenerator::isAudioExtension(".mp4"));
    EXPECT_FALSE(rt::ThumbnailGenerator::isAudioExtension(".png"));
}

// ═══════════════════════════════════════════════════════════════════════════
//  Thumbnail struct tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(ThumbnailStruct, EmptyByDefault)
{
    rt::Thumbnail t;
    EXPECT_TRUE(t.empty());
    EXPECT_FALSE(t.valid);
    EXPECT_EQ(t.width, 0u);
    EXPECT_EQ(t.height, 0u);
    EXPECT_EQ(t.type, rt::MediaType::Unknown);
}

TEST(ThumbnailStruct, MemoryUsage)
{
    rt::Thumbnail t;
    t.width = 160;
    t.height = 120;
    t.stride = 640;
    t.pixels.resize(160 * 120 * 4, 0);
    t.valid = true;

    EXPECT_FALSE(t.empty());
    EXPECT_GT(t.memoryUsage(), 160u * 120u * 4u);
}

// ═══════════════════════════════════════════════════════════════════════════
//  ThumbnailKey / hash
// ═══════════════════════════════════════════════════════════════════════════

TEST(ThumbnailKey, Equality)
{
    rt::ThumbnailKey a{"path/to/file.mp4", 160};
    rt::ThumbnailKey b{"path/to/file.mp4", 160};
    rt::ThumbnailKey c{"path/to/other.mp4", 160};
    rt::ThumbnailKey d{"path/to/file.mp4", 320};

    EXPECT_EQ(a, b);
    EXPECT_FALSE(a == c);
    EXPECT_FALSE(a == d);
}

TEST(ThumbnailKey, HashConsistency)
{
    rt::ThumbnailKeyHash hash;
    rt::ThumbnailKey a{"path/to/file.mp4", 160};
    rt::ThumbnailKey b{"path/to/file.mp4", 160};
    rt::ThumbnailKey c{"path/to/other.mp4", 160};

    EXPECT_EQ(hash(a), hash(b));
    // Different keys should (usually) produce different hashes
    // Not guaranteed, but extremely likely for different paths
    EXPECT_NE(hash(a), hash(c));
}

// ═══════════════════════════════════════════════════════════════════════════
//  ThumbnailGenerator tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(ThumbnailGenerator, ConstructionDefaults)
{
    rt::ThumbnailGenerator gen(1, 200, 150);
    EXPECT_EQ(gen.defaultWidth(), 200u);
    EXPECT_EQ(gen.defaultHeight(), 150u);
    EXPECT_EQ(gen.cacheCount(), 0u);
    EXPECT_EQ(gen.cacheMemoryUsed(), 0u);
    EXPECT_EQ(gen.pendingCount(), 0u);
}

TEST(ThumbnailGenerator, SetDefaultSize)
{
    rt::ThumbnailGenerator gen(1);
    gen.setDefaultSize(320, 240);
    EXPECT_EQ(gen.defaultWidth(), 320u);
    EXPECT_EQ(gen.defaultHeight(), 240u);

    // Zero clamps to defaults
    gen.setDefaultSize(0, 0);
    EXPECT_EQ(gen.defaultWidth(), 160u);
    EXPECT_EQ(gen.defaultHeight(), 120u);
}

// Placeholders for missing/undecodable files are deliberately invalid and
// never cached (83b650f) so the real thumbnail can replace them later; cache
// behaviour therefore needs a real, decodable file on disk.
static fs::path writeTestPng(const std::string& name, int w = 320, int h = 240)
{
    const auto dir = fs::temp_directory_path() / "rt_thumbnail_tests";
    fs::create_directories(dir);
    const auto path = dir / name;
    QImage img(w, h, QImage::Format_RGBA8888);
    img.fill(QColor(200, 80, 40));
    EXPECT_TRUE(img.save(QString::fromStdWString(path.wstring()), "PNG"));
    return path;
}

TEST(ThumbnailGenerator, GenerateSyncPlaceholder)
{
    rt::ThumbnailGenerator gen(1, 80, 60);

    // A non-existent file with unknown extension gets a drawable placeholder
    // that is flagged invalid and left out of the cache.
    auto thumb = gen.generateSync(fs::path("fake_file.xyz"), 80);

    ASSERT_NE(thumb, nullptr);
    EXPECT_FALSE(thumb->valid);
    EXPECT_EQ(thumb->width, 80u);
    EXPECT_FALSE(thumb->empty());
    EXPECT_GT(thumb->pixels.size(), 0u);
    EXPECT_EQ(gen.cacheCount(), 0u);
}

TEST(ThumbnailGenerator, GenerateSyncVideoPlaceholder)
{
    // Without a MediaPool, video thumbnails fall back to placeholders
    rt::ThumbnailGenerator gen(1, 80, 60);

    auto thumb = gen.generateSync(fs::path("test_video.mp4"), 80);

    ASSERT_NE(thumb, nullptr);
    EXPECT_FALSE(thumb->valid);
    EXPECT_EQ(thumb->width, 80u);
    EXPECT_FALSE(thumb->empty());
}

TEST(ThumbnailGenerator, CacheAfterSync)
{
    rt::ThumbnailGenerator gen(1, 80, 60);

    EXPECT_FALSE(gen.isCached(fs::path("nonexistent.xyz"), 80));

    // Missing file: placeholder is returned but not cached.
    ASSERT_NE(gen.generateSync(fs::path("test.xyz"), 80), nullptr);
    EXPECT_EQ(gen.cacheCount(), 0u);

    // Real image: cached.
    const auto png = writeTestPng("cache_after_sync.png");
    auto thumb = gen.generateSync(png, 80);
    ASSERT_NE(thumb, nullptr);
    EXPECT_TRUE(thumb->valid);
    EXPECT_TRUE(gen.isCached(png, 80));
    EXPECT_EQ(gen.cacheCount(), 1u);
    EXPECT_GT(gen.cacheMemoryUsed(), 0u);
}

TEST(ThumbnailGenerator, ClearCache)
{
    rt::ThumbnailGenerator gen(1, 80, 60);
    (void)gen.generateSync(writeTestPng("clear_a.png"), 80);
    (void)gen.generateSync(writeTestPng("clear_b.png"), 80);
    EXPECT_EQ(gen.cacheCount(), 2u);

    gen.clearCache();
    EXPECT_EQ(gen.cacheCount(), 0u);
    EXPECT_EQ(gen.cacheMemoryUsed(), 0u);
}

TEST(ThumbnailGenerator, AsyncRequest)
{
    rt::ThumbnailGenerator gen(2, 80, 60);

    std::atomic<bool> called{false};
    std::shared_ptr<rt::Thumbnail> received;

    gen.requestThumbnail(
        writeTestPng("async_test.png"),
        [&](const fs::path&, std::shared_ptr<rt::Thumbnail> thumb) {
            received = thumb;
            called = true;
        },
        80);

    // Wait for callback (with timeout)
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!called && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

    EXPECT_TRUE(called);
    ASSERT_NE(received, nullptr);
    EXPECT_TRUE(received->valid);
}

TEST(ThumbnailGenerator, BatchRequest)
{
    rt::ThumbnailGenerator gen(2, 80, 60);

    std::atomic<int> count{0};
    std::vector<fs::path> files = {
        fs::path("batch1.xyz"),
        fs::path("batch2.xyz"),
        fs::path("batch3.xyz")
    };

    gen.requestBatch(files,
        [&](const fs::path&, std::shared_ptr<rt::Thumbnail>) {
            ++count;
        },
        80);

    // Wait for all callbacks
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (count < 3 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

    EXPECT_EQ(count.load(), 3);
}

TEST(ThumbnailGenerator, CancelAll)
{
    rt::ThumbnailGenerator gen(1, 80, 60);

    // Queue many requests
    for (int i = 0; i < 100; ++i)
    {
        gen.requestThumbnail(
            fs::path("cancel_" + std::to_string(i) + ".xyz"),
            [](const fs::path&, std::shared_ptr<rt::Thumbnail>) {},
            80);
    }

    gen.cancelAll();

    // After cancel, pending should be 0 or very low
    // (some may have already started processing)
    EXPECT_LE(gen.pendingCount(), 1u);
}

TEST(ThumbnailGenerator, CachedSyncReturnsFast)
{
    rt::ThumbnailGenerator gen(1, 80, 60);
    const auto png = writeTestPng("cached_test.png");

    // First call generates
    auto t1 = gen.generateSync(png, 80);
    ASSERT_NE(t1, nullptr);

    // Second call should return the cached version
    auto t2 = gen.generateSync(png, 80);
    ASSERT_NE(t2, nullptr);

    // Should be the same pointer (from cache)
    EXPECT_EQ(t1.get(), t2.get());
}

TEST(ThumbnailGenerator, DifferentWidthsDifferentCache)
{
    rt::ThumbnailGenerator gen(1, 80, 60);
    const auto png = writeTestPng("size_test.png");

    auto t1 = gen.generateSync(png, 80);
    auto t2 = gen.generateSync(png, 160);

    ASSERT_NE(t1, nullptr);
    ASSERT_NE(t2, nullptr);
    EXPECT_NE(t1.get(), t2.get());
    EXPECT_EQ(gen.cacheCount(), 2u);
}

// ═══════════════════════════════════════════════════════════════════════════
//  ThumbnailGrid tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(ThumbnailGrid, EmptyByDefault)
{
    rt::ThumbnailGrid grid;
    EXPECT_EQ(grid.itemCount(), 0);
    EXPECT_EQ(grid.visibleItemCount(), 0);
    EXPECT_EQ(grid.selectedIndex(), -1);
    EXPECT_EQ(grid.selectedItem(), nullptr);
}

TEST(ThumbnailGrid, AddAndRemoveItems)
{
    rt::ThumbnailGrid grid;

    grid.addItem(fs::path("video.mp4"));
    EXPECT_EQ(grid.itemCount(), 1);

    grid.addItem(fs::path("image.png"));
    EXPECT_EQ(grid.itemCount(), 2);

    EXPECT_TRUE(grid.removeItem(fs::path("video.mp4")));
    EXPECT_EQ(grid.itemCount(), 1);

    EXPECT_FALSE(grid.removeItem(fs::path("nonexistent.xyz")));
    EXPECT_EQ(grid.itemCount(), 1);
}

TEST(ThumbnailGrid, AddBatch)
{
    rt::ThumbnailGrid grid;

    std::vector<fs::path> files = {
        fs::path("a.mp4"),
        fs::path("b.png"),
        fs::path("c.wav")
    };
    grid.addItems(files);

    EXPECT_EQ(grid.itemCount(), 3);
    EXPECT_EQ(grid.visibleItemCount(), 3);
}

TEST(ThumbnailGrid, ClearItems)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("a.mp4"));
    grid.addItem(fs::path("b.png"));
    grid.clearItems();
    EXPECT_EQ(grid.itemCount(), 0);
    EXPECT_EQ(grid.selectedIndex(), -1);
}

#ifdef ROUNDTABLE_HAS_FFMPEG
TEST(ThumbnailGrid, HoveringShowsTheVideoWithoutHoldingUpTheWindow)
{
    QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    const std::string path = folder.filePath("clip.mp4").toStdString();
    ASSERT_TRUE(rt_test::writeIndexedVideo(path));
    rt::MediaPool pool(std::make_shared<rt::FrameCache>(64ull << 20));
    rt::ThumbnailGrid grid;
    grid.setMediaPool(&pool);
    grid.addItem(path, rt::MediaType::Video, pool.open(path));
    auto still = std::make_shared<rt::Thumbnail>();
    still->width = 2;
    still->height = 1;
    still->stride = 8;
    still->pixels.assign(8, 128);
    still->valid = true;
    grid.mutableItems()[0].thumbnail = still;
    grid.resize(300, 300);
    grid.show();

    // The picture under the mouse has the number of its frame in stripes.
    const QRect cell(8 + 4, 8 + 2, grid.cellWidth() - 6, 120 - 4);   // as paintEvent() lays it out
    const auto hover = [&](double along) {
        const QPointF at(cell.left() + along * cell.width(), cell.center().y());
        QMouseEvent move(QEvent::MouseMove, at, grid.mapToGlobal(at), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&grid, &move);
    };
    const auto frame = [&] {
        const QImage shown = grid.grab().toImage();
        int index = 0;
        for (int bit = 0; bit < rt_test::kBits; ++bit) {
            const int x = cell.left() + (2 * bit + 1) * cell.width() / (2 * rt_test::kBits);
            const QColor color = shown.pixelColor(QPoint(x, cell.center().y()) * shown.devicePixelRatio());
            if (color.green() > 60 && color.green() < 195) return -1;   // the still picture
            if (color.green() > 128) index |= 1 << bit;
        }
        return index;
    };
    const auto showsFrameAt = [&](double along) {
        return std::abs(frame() - along * (rt_test::kFrames - 1)) <= 2;
    };
    ASSERT_EQ(frame(), -1);
    hover(0.125);   // where two stripes meet: the position line hides nothing
    EXPECT_EQ(frame(), -1) << "the window waited for the decoder";
    for (const double along : {0.25, 0.5, 0.75}) hover(along);
    ASSERT_TRUE(QTest::qWaitFor([&] { return showsFrameAt(0.75); }));
    hover(0.25);
    ASSERT_TRUE(QTest::qWaitFor([&] { return showsFrameAt(0.25); }));

    // Gone before the picture came: it must not show.
    hover(0.5);
    QEvent leave(QEvent::Leave);
    QCoreApplication::sendEvent(&grid, &leave);
    QTest::qWait(100);
    EXPECT_EQ(frame(), -1);
}
#endif

TEST(ThumbnailGrid, Selection)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("a.mp4"));
    grid.addItem(fs::path("b.png"));
    grid.addItem(fs::path("c.wav"));

    grid.selectItem(1);
    EXPECT_EQ(grid.selectedIndex(), 1);
    ASSERT_NE(grid.selectedItem(), nullptr);
    EXPECT_EQ(grid.selectedItem()->filePath, fs::path("b.png"));
    EXPECT_TRUE(grid.selectedItem()->selected);

    grid.selectItem(2);
    EXPECT_EQ(grid.selectedIndex(), 2);
    EXPECT_FALSE(grid.items()[1].selected);
    EXPECT_TRUE(grid.items()[2].selected);

    grid.clearSelection();
    EXPECT_EQ(grid.selectedIndex(), -1);
}

TEST(ThumbnailGrid, SelectionOutOfRange)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("a.mp4"));

    grid.selectItem(5);
    EXPECT_EQ(grid.selectedIndex(), -1);

    grid.selectItem(-3);
    EXPECT_EQ(grid.selectedIndex(), -1);
}

TEST(ThumbnailGrid, TextFilter)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("intro_video.mp4"));
    grid.addItem(fs::path("outro_video.mp4"));
    grid.addItem(fs::path("background.png"));
    grid.addItem(fs::path("music.wav"));

    EXPECT_EQ(grid.visibleItemCount(), 4);

    grid.setFilter("video");
    EXPECT_EQ(grid.visibleItemCount(), 2);

    grid.setFilter("intro");
    EXPECT_EQ(grid.visibleItemCount(), 1);

    grid.setFilter("nonexistent");
    EXPECT_EQ(grid.visibleItemCount(), 0);

    grid.setFilter("");
    EXPECT_EQ(grid.visibleItemCount(), 4);
}

TEST(ThumbnailGrid, TextFilterCaseInsensitive)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("MyVideo.MP4"));
    grid.addItem(fs::path("background.png"));

    grid.setFilter("myvideo");
    EXPECT_EQ(grid.visibleItemCount(), 1);

    grid.setFilter("MYVIDEO");
    EXPECT_EQ(grid.visibleItemCount(), 1);
}

TEST(ThumbnailGrid, TypeFilter)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("clip.mp4"));
    grid.addItem(fs::path("photo.png"));
    grid.addItem(fs::path("track.wav"));
    grid.addItem(fs::path("track2.wav"));

    EXPECT_EQ(grid.visibleItemCount(), 4);

    grid.setTypeFilter(rt::MediaType::Audio);
    EXPECT_EQ(grid.visibleItemCount(), 2);

    grid.setTypeFilter(rt::MediaType::Video);
    EXPECT_EQ(grid.visibleItemCount(), 1);

    grid.setTypeFilter(rt::MediaType::Unknown); // All
    EXPECT_EQ(grid.visibleItemCount(), 4);
}

TEST(ThumbnailGrid, CombinedFilters)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("intro_clip.mp4"));
    grid.addItem(fs::path("outro_clip.mp4"));
    grid.addItem(fs::path("intro_music.wav"));
    grid.addItem(fs::path("bg.png"));

    grid.setFilter("intro");
    EXPECT_EQ(grid.visibleItemCount(), 2);

    grid.setTypeFilter(rt::MediaType::Video);
    EXPECT_EQ(grid.visibleItemCount(), 1);
    EXPECT_TRUE(grid.items()[0].visible);    // intro_clip.mp4
    EXPECT_FALSE(grid.items()[1].visible);   // outro_clip.mp4
    EXPECT_FALSE(grid.items()[2].visible);   // intro_music.wav
    EXPECT_FALSE(grid.items()[3].visible);   // bg.png
}

TEST(ThumbnailGrid, Zoom)
{
    rt::ThumbnailGrid grid;

    EXPECT_FLOAT_EQ(grid.zoom(), 1.0f);
    int defaultWidth = grid.cellWidth();

    grid.setZoom(2.0f);
    EXPECT_FLOAT_EQ(grid.zoom(), 2.0f);
    EXPECT_GT(grid.cellWidth(), defaultWidth);

    grid.setZoom(0.5f);
    EXPECT_FLOAT_EQ(grid.zoom(), 0.5f);
    EXPECT_LT(grid.cellWidth(), defaultWidth);

    // Clamped range
    grid.setZoom(0.1f);
    EXPECT_FLOAT_EQ(grid.zoom(), 0.3f);

    grid.setZoom(10.0f);
    EXPECT_FLOAT_EQ(grid.zoom(), 3.0f);
}

TEST(ThumbnailGrid, AutoDetectsMediaType)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("clip.mp4"));
    grid.addItem(fs::path("photo.png"));
    grid.addItem(fs::path("track.wav"));

    ASSERT_EQ(grid.items().size(), 3u);
    EXPECT_EQ(grid.items()[0].type, rt::MediaType::Video);
    EXPECT_EQ(grid.items()[1].type, rt::MediaType::Image);
    EXPECT_EQ(grid.items()[2].type, rt::MediaType::Audio);
}

TEST(ThumbnailGrid, ItemSignals)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("clip.mp4"));
    grid.addItem(fs::path("photo.png"));

    QSignalSpy selSpy(&grid, &rt::ThumbnailGrid::itemSelected);

    grid.selectItem(0);
    EXPECT_EQ(selSpy.count(), 1);

    grid.selectItem(1);
    EXPECT_EQ(selSpy.count(), 2);

    // Re-select same index: no signal
    grid.selectItem(1);
    EXPECT_EQ(selSpy.count(), 2);
}

TEST(ThumbnailGrid, RemoveSelectedUpdatesIndex)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("a.mp4"));
    grid.addItem(fs::path("b.png"));
    grid.addItem(fs::path("c.wav"));

    grid.selectItem(1);
    EXPECT_EQ(grid.selectedIndex(), 1);

    // Remove the selected item
    grid.removeItem(fs::path("b.png"));
    EXPECT_EQ(grid.selectedIndex(), -1);
    EXPECT_EQ(grid.itemCount(), 2);
}

TEST(ThumbnailGrid, RemoveBeforeSelectedShiftsIndex)
{
    rt::ThumbnailGrid grid;
    grid.addItem(fs::path("a.mp4"));
    grid.addItem(fs::path("b.png"));
    grid.addItem(fs::path("c.wav"));

    grid.selectItem(2);
    EXPECT_EQ(grid.selectedIndex(), 2);

    // Remove item before the selected one
    grid.removeItem(fs::path("a.mp4"));
    EXPECT_EQ(grid.selectedIndex(), 1);  // shifted down
}

// ═══════════════════════════════════════════════════════════════════════════
//  ProjectBin tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(ProjectBin, Construction)
{
    rt::ProjectBin bin;
    EXPECT_EQ(bin.itemCount(), 0);
    EXPECT_NE(bin.grid(), nullptr);
    EXPECT_NE(bin.searchField(), nullptr);
    EXPECT_NE(bin.zoomSlider(), nullptr);
}

TEST(ProjectBin, RecognizesGeneratedBarsAndToneAssets)
{
    EXPECT_TRUE(rt::ProjectBin::isBarsAndTone(
        fs::path("project/Bars and Tone/Bars and Tone.mkv")));
    EXPECT_TRUE(rt::ProjectBin::isBarsAndTone(
        fs::path("project/BARS AND TONE/Test Pattern.mkv")));
    EXPECT_FALSE(rt::ProjectBin::isBarsAndTone(
        fs::path("project/imports/Bars and Tone.mkv")));
    EXPECT_FALSE(rt::ProjectBin::isColorMatte(
        fs::path("project/Bars and Tone/Bars and Tone.mkv")));
}

TEST(ProjectBin, AddAndQueryFiles)
{
    rt::ProjectBin bin;

    std::vector<fs::path> files = {
        fs::path("clip1.mp4"),
        fs::path("clip2.mp4"),
        fs::path("photo.png"),
        fs::path("track.wav")
    };
    bin.addFiles(files);

    EXPECT_EQ(bin.itemCount(), 4);
    EXPECT_EQ(bin.allFiles().size(), 4u);
}

static void writeSilentWav(const fs::path& wav)
{
    {
        // 0.5 s of 16-bit mono silence at 48 kHz.
        const uint32_t rate = 48000, frames = rate / 2, dataBytes = frames * 2;
        std::ofstream out(wav, std::ios::binary);
        auto u32 = [&](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
        auto u16 = [&](uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };
        out.write("RIFF", 4); u32(36 + dataBytes); out.write("WAVE", 4);
        out.write("fmt ", 4); u32(16); u16(1); u16(1); u32(rate); u32(rate * 2); u16(2); u16(16);
        out.write("data", 4); u32(dataBytes);
        const std::vector<char> silence(dataBytes, 0);
        out.write(silence.data(), static_cast<std::streamsize>(silence.size()));
        ASSERT_TRUE(out.good());
    }
}

// Importing probed each file with FFmpeg on the UI thread (25-300 ms a
// file, 11 s for one .mxf). The probe now runs in the background and the
// item gets its handle (and the row its duration) when it lands.
TEST(ProjectBin, ImportProbesMediaInTheBackground)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const fs::path wav = fs::path(dir.path().toStdWString()) / "tone.wav";
    writeSilentWav(wav);
    rt::MediaPool pool;
    rt::ProjectBin bin;
    bin.setMediaPool(&pool);
    bin.addFiles({wav});
    ASSERT_EQ(bin.itemCount(), 1);
    auto handle = [&]() -> uint64_t {
        for (const auto& item : bin.grid()->items())
            if (!item.isFolder && item.filePath == wav) return item.mediaHandle;
        return 0;
    };
    EXPECT_EQ(handle(), 0u);   // returned before the probe

    QElapsedTimer timer;
    timer.start();
    while (handle() == 0 && timer.elapsed() < 10000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    EXPECT_NE(handle(), 0u);
    EXPECT_TRUE(pool.isPathOpen(wav));

    // Importing it again is instant: already probed.
    bin.addFiles({wav});
    EXPECT_NE(bin.grid()->items().back().mediaHandle, 0u);
}

TEST(ProjectBin, PoolRebindingResetsTreeAndGridHandlesAndReprobesDuplicates)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const fs::path root(dir.path().toStdWString());
    const auto wav = root / "tone.wav";
    const auto other = root / "other.wav";
    writeSilentWav(wav);
    writeSilentWav(other);
    rt::MediaPool a, b;
    rt::ProjectBin bin;
    bin.setMediaPool(&a);
    const auto oldHandle = a.open(wav);
    ASSERT_NE(oldHandle, 0u);
    bin.addFiles({wav, wav});
    auto* tree = bin.findChild<rt::MediaDragTreeWidget*>();
    ASSERT_NE(tree, nullptr);
    ASSERT_EQ(tree->topLevelItemCount(), 2);
    auto* first = tree->topLevelItem(0);
    auto* second = tree->topLevelItem(1);
    const auto check = [&](uint64_t expected) {
        EXPECT_EQ(first->data(0, Qt::UserRole + 1).toULongLong(), expected);
        EXPECT_EQ(second->data(0, Qt::UserRole + 1).toULongLong(), expected);
        for (const auto& item : bin.grid()->items()) EXPECT_EQ(item.mediaHandle, expected);
    };
    check(oldHandle);
    bin.searchField()->setText("no match");
    ASSERT_TRUE(first->isHidden());
    // A different source owns this very same numeric handle in the new pool.
    ASSERT_EQ(b.open(other), oldHandle);
    const auto newHandle = b.open(wav);
    ASSERT_NE(newHandle, oldHandle);
    ASSERT_NE(newHandle, 0u);
    bin.setMediaPool(nullptr);
    check(0);
    bin.setMediaPool(&b);
    check(0);
    QElapsedTimer timer;
    timer.start();
    while (first->data(0, Qt::UserRole + 1).toULongLong() != newHandle &&
           timer.elapsed() < 10000)
        QTest::qWait(5);
    check(newHandle);
    EXPECT_TRUE(first->isHidden());
    bin.searchField()->clear();
    EXPECT_FALSE(first->isHidden());
    // A direct replacement must also retire the existing tree roles.
    bin.setMediaPool(&a);
    check(0);
    timer.restart();
    while (first->data(0, Qt::UserRole + 1).toULongLong() != oldHandle &&
           timer.elapsed() < 10000)
        QTest::qWait(5);
    check(oldHandle);
}

TEST(ProjectBin, ExplicitReimportCreatesIndependentBinItems)
{
    rt::ProjectBin bin;
    const fs::path source("same-source.mov");

    bin.addFiles({source});
    bin.addFiles({source});

    EXPECT_EQ(bin.itemCount(), 2);
    const auto items = bin.exportBinItems();
    ASSERT_EQ(items.size(), 2u);
    EXPECT_EQ(items[0].path, source);
    EXPECT_EQ(items[1].path, source);
    EXPECT_NE(items[0].id, items[1].id);
}

TEST(ProjectBin, AutomaticNamedImportDoesNotDuplicateExistingSource)
{
    rt::ProjectBin bin;
    const fs::path source("synced-voice.wav");
    const fs::path alreadyImported("already-imported.wav");

    bin.addFiles({alreadyImported});
    bin.addMissingFilesToNamedBin(
        {source, source, alreadyImported}, "VO");
    bin.addMissingFilesToNamedBin({source}, "VO");

    const auto items = bin.exportBinItems();
    ASSERT_EQ(items.size(), 2u);
    EXPECT_EQ(items[0].path, alreadyImported);
    EXPECT_EQ(items[1].path, source);
}

TEST(ProjectBin, RemoveItemByIdTargetsSelectedDuplicate)
{
    rt::ProjectBin bin;
    const fs::path source("same-source.wav");
    bin.addFiles({source, source});

    const auto before = bin.exportBinItems();
    ASSERT_EQ(before.size(), 2u);
    ASSERT_NE(before[0].id, before[1].id);

    EXPECT_TRUE(bin.removeItemById(before[1].id));
    const auto after = bin.exportBinItems();
    ASSERT_EQ(after.size(), 1u);
    EXPECT_EQ(after.front().id, before[0].id);
    EXPECT_FALSE(bin.removeItemById(before[1].id));
}

// Undo of a snapshot-based bin edit must restore items exactly (same id,
// name, label) without re-importing them by path: re-import re-opened every
// file on the UI thread (an 11 s FFmpeg probe for one .mxf).
TEST(ProjectBin, UndoDeleteRestoresItemIdentity)
{
    rt::Project project;
    rt::CommandStack stack;
    rt::ProjectBin bin;
    bin.setProject(&project);
    bin.setCommandStack(&stack);

    std::vector<rt::Project::BinItem> items(3);
    items[0] = {101, fs::path("a.mp4"), "Renamed A", 0xFF3366CC};
    items[1] = {102, fs::path("b.png"), "Renamed B", 0xFF888888};
    items[2] = {103, fs::path("a.mp4"), "Duplicate A", 0xFFCC3333};
    bin.restoreBinModel(items, {});
    ASSERT_EQ(bin.itemCount(), 3);

    auto* tree = bin.findChild<rt::MediaDragTreeWidget*>();
    ASSERT_NE(tree, nullptr);
    tree->selectAll();
    QTest::keyClick(tree, Qt::Key_Delete);
    ASSERT_EQ(bin.itemCount(), 0);
    ASSERT_TRUE(stack.canUndo());

    stack.undo();
    const auto restored = bin.exportBinItems();
    ASSERT_EQ(restored.size(), items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        EXPECT_EQ(restored[i].id, items[i].id);
        EXPECT_EQ(restored[i].path, items[i].path);
        EXPECT_EQ(restored[i].displayName, items[i].displayName);
        EXPECT_EQ(restored[i].labelColor, items[i].labelColor);
    }

    stack.redo();
    EXPECT_EQ(bin.itemCount(), 0);
}

namespace {

class ProjectBinSequenceHistory : public ::testing::Test
{
protected:
    rt::Project project;
    rt::CommandStack stack;
    rt::ProjectBin bin;
    rt::MediaDragTreeWidget* tree{};

    void SetUp() override
    {
        bin.setProject(&project);
        bin.setCommandStack(&stack);
        tree = bin.findChild<rt::MediaDragTreeWidget*>();
        ASSERT_NE(tree, nullptr);
    }

    bool selectSequence(size_t index)
    {
        bin.refreshSequences();
        for (QTreeWidgetItemIterator it(tree); *it; ++it) {
            if (!(*it)->data(0, Qt::UserRole + 3).toBool() ||
                (*it)->data(0, Qt::UserRole + 4).toULongLong() != index) continue;
            tree->clearSelection();
            tree->setCurrentItem(*it);
            return true;
        }
        return false;
    }
};

TEST_F(ProjectBinSequenceHistory, PasteAndDuplicateRetainTheSameObjectsAcrossHistoryJumps)
{
    auto* original = project.timeline();
    ASSERT_TRUE(selectSequence(0));
    ASSERT_TRUE(bin.copySelection());
    ASSERT_TRUE(bin.pasteClipboard());
    ASSERT_EQ(project.sequenceCount(), 2u);
    auto* pasted = project.sequence(1);
    const auto pastedId = pasted->id();
    EXPECT_NE(pastedId, original->id());
    ASSERT_TRUE(selectSequence(1));
    ASSERT_TRUE(bin.duplicateSelection());
    ASSERT_EQ(project.sequenceCount(), 3u);
    auto* duplicate = project.sequence(2);
    const auto duplicateId = duplicate->id();
    EXPECT_NE(duplicateId, pastedId);
    for (int pass = 0; pass < 3; ++pass) {
        ASSERT_TRUE(stack.jumpToIndex(0));
        ASSERT_EQ(project.sequenceCount(), 1u);
        EXPECT_EQ(project.timeline(), original);
        ASSERT_TRUE(stack.jumpToIndex(2));
        ASSERT_EQ(project.sequenceCount(), 3u);
        EXPECT_EQ(project.sequence(1), pasted);
        EXPECT_EQ(project.sequence(2), duplicate);
        EXPECT_EQ(project.sequence(1)->id(), pastedId);
        EXPECT_EQ(project.sequence(2)->id(), duplicateId);
    }
}

TEST_F(ProjectBinSequenceHistory, DeleteRestoresActiveSequenceAndTabsEveryTime)
{
    auto* selected = project.addSequence("Selected");
    auto* next = project.addSequence("Next");
    project.setActiveSequence(1);
    project.setOpenSequenceIndices({0, 1, 2});
    ASSERT_TRUE(selectSequence(1));
    QTest::keyClick(tree, Qt::Key_Delete);
    ASSERT_EQ(project.sequenceCount(), 2u);
    for (int pass = 0; pass < 3; ++pass) {
        EXPECT_EQ(project.timeline(), next);
        EXPECT_EQ(project.openSequenceIndices(), (std::vector<size_t>{0, 1}));
        ASSERT_TRUE(stack.undo());
        ASSERT_EQ(project.sequenceCount(), 3u);
        EXPECT_EQ(project.timeline(), selected);
        EXPECT_EQ(project.openSequenceIndices(), (std::vector<size_t>{0, 1, 2}));
        ASSERT_TRUE(stack.redo());
        ASSERT_EQ(project.sequenceCount(), 2u);
    }
}

TEST_F(ProjectBinSequenceHistory, LastSequenceAlternatesWithOneReplacement)
{
    auto* original = project.timeline();
    const auto originalId = original->id();
    ASSERT_TRUE(selectSequence(0));
    QTest::keyClick(tree, Qt::Key_Backspace);
    ASSERT_EQ(stack.undoCount(), 1u);
    ASSERT_EQ(project.sequenceCount(), 1u);
    auto* replacement = project.timeline();
    const auto replacementId = replacement->id();
    EXPECT_NE(originalId, replacementId);
    for (int pass = 0; pass < 3; ++pass) {
        ASSERT_TRUE(stack.undo());
        ASSERT_EQ(project.sequenceCount(), 1u);
        EXPECT_EQ(project.timeline(), original);
        EXPECT_EQ(project.timeline()->id(), originalId);
        ASSERT_TRUE(stack.redo());
        ASSERT_EQ(project.sequenceCount(), 1u);
        EXPECT_EQ(project.timeline(), replacement);
        EXPECT_EQ(project.timeline()->id(), replacementId);
        EXPECT_EQ(project.openSequenceIndices(), (std::vector<size_t>{0}));
    }
}

TEST_F(ProjectBinSequenceHistory, ClipboardFollowsNestedChildOrRejectsItsRemoval)
{
    auto* track = project.timeline()->addVideoTrack("Nested");
    project.addSequence("Sibling");
    auto* child = project.addSequence("Child");
    ASSERT_NE(child, nullptr);
    auto nested = std::make_unique<rt::SequenceClip>();
    nested->setSequenceIndex(2); // index-only reference like a newly loaded clip
    nested->setDuration(1000);
    auto* ref = static_cast<rt::SequenceClip*>(track->addClip(std::move(nested)));
    ASSERT_NE(ref, nullptr);
    ASSERT_TRUE(selectSequence(0));
    ASSERT_TRUE(bin.copySelection());

    ASSERT_TRUE(selectSequence(2));
    QTest::keyClick(tree, Qt::Key_Delete);
    ASSERT_EQ(project.sequenceCount(), 3u);
    EXPECT_EQ(stack.undoCount(), 0u);
    ASSERT_TRUE(selectSequence(1));
    QTest::keyClick(tree, Qt::Key_Delete);
    ASSERT_EQ(project.sequenceCount(), 2u);
    EXPECT_EQ(ref->sequenceIndex(), 1u);
    EXPECT_EQ(ref->sequenceId(), child->id());
    ASSERT_TRUE(bin.pasteClipboard());
    ASSERT_EQ(project.sequenceCount(), 3u);
    const auto* pasted = project.sequence(2);
    ASSERT_GT(pasted->trackCount(), 0u);
    auto* copy = dynamic_cast<const rt::SequenceClip*>(pasted->track(pasted->trackCount() - 1)->clip(0));
    ASSERT_NE(copy, nullptr);
    EXPECT_EQ(copy->sequenceIndex(), 1u);
    EXPECT_EQ(copy->sequenceId(), child->id());

    ASSERT_TRUE(stack.undo()); // remove pasted parent
    ASSERT_TRUE(selectSequence(0));
    QTest::keyClick(tree, Qt::Key_Delete); // remove original parent
    ASSERT_EQ(project.timeline(), child);
    ASSERT_TRUE(selectSequence(0));
    QTest::keyClick(tree, Qt::Key_Delete); // now deleting the child is legal
    ASSERT_TRUE(bin.duplicateSequence(0));
    ASSERT_TRUE(stack.undo()); // keep a redo branch for the rejected paste
    const auto undoCount = stack.undoCount();
    EXPECT_FALSE(bin.pasteClipboard());
    EXPECT_EQ(project.sequenceCount(), 1u);
    EXPECT_EQ(stack.undoCount(), undoCount);
    EXPECT_TRUE(stack.canRedo());
}

TEST_F(ProjectBinSequenceHistory, DuplicateShortcutPreservesClipboardAndRenameHistory)
{
    auto* original = project.timeline();
    const auto initial = original->name();
    ASSERT_TRUE(bin.renameSequence(0, "Edited"));
    ASSERT_FALSE(bin.renameSequence(0, "  "));
    ASSERT_TRUE(selectSequence(0));
    ASSERT_TRUE(bin.copySelection());
    ASSERT_TRUE(bin.renameSequence(0, "New name"));
    ASSERT_TRUE(selectSequence(0));
    QTest::keyClick(tree, Qt::Key_D, Qt::ControlModifier);
    ASSERT_EQ(project.sequenceCount(), 2u);
    EXPECT_EQ(project.sequence(1)->name(), "New name Copy");
    ASSERT_TRUE(bin.pasteClipboard());
    ASSERT_EQ(project.sequenceCount(), 3u);
    EXPECT_EQ(project.sequence(2)->name().find("Edited"), 0u);
    ASSERT_TRUE(stack.jumpToIndex(0));
    EXPECT_EQ(original->name(), initial);
    ASSERT_TRUE(stack.jumpToIndex(4));
    EXPECT_EQ(original->name(), "New name");
}

TEST_F(ProjectBinSequenceHistory, MultiDeleteIsOneUndoAndRestoresOriginalTabs)
{
    auto* first = project.timeline();
    auto* second = project.addSequence("Second");
    project.setActiveSequence(1);
    project.setOpenSequenceIndices({0, 1});
    ASSERT_TRUE(selectSequence(0));
    tree->selectAll();
    ASSERT_EQ(tree->selectedItems().size(), 2);
    QTest::keyClick(tree, Qt::Key_Delete);
    ASSERT_EQ(stack.undoCount(), 1u);
    ASSERT_EQ(project.sequenceCount(), 1u);
    const auto* replacement = project.timeline();
    for (int pass = 0; pass < 3; ++pass) {
        ASSERT_TRUE(stack.undo());
        ASSERT_EQ(project.sequence(0), first);
        ASSERT_EQ(project.timeline(), second);
        EXPECT_EQ(project.openSequenceIndices(), (std::vector<size_t>{0, 1}));
        ASSERT_TRUE(stack.redo());
        ASSERT_EQ(project.timeline(), replacement);
    }
}

TEST_F(ProjectBinSequenceHistory, StaleHistoryNeverExtractsAPreviousSiblingOrReplacement)
{
    project.addSequence("Earlier");
    auto* target = project.addSequence("Target");
    auto* sibling = project.addSequence("Sibling");
    ASSERT_TRUE(selectSequence(2));
    QTest::keyClick(tree, Qt::Key_Delete);
    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(project.sequence(2), target);
    ASSERT_TRUE(project.removeSequence(1)); // outside the command stack
    ASSERT_EQ(project.sequence(2), sibling);
    stack.redo();
    ASSERT_EQ(project.sequenceCount(), 3u);
    EXPECT_EQ(project.sequence(1), target);
    EXPECT_EQ(project.sequence(2), sibling);

    ASSERT_TRUE(project.removeSequence(2));
    ASSERT_TRUE(project.removeSequence(1));
    ASSERT_TRUE(selectSequence(0));
    QTest::keyClick(tree, Qt::Key_Delete);
    ASSERT_TRUE(project.removeSequence(0));
    const auto externalId = project.timeline()->id();
    stack.undo();
    EXPECT_EQ(project.timeline()->id(), externalId);
}

TEST_F(ProjectBinSequenceHistory, IconMenuDuplicateAndDeleteSurviveThreeCycles)
{
    auto* target = project.addSequence("Cut");
    bin.refreshSequences();
    auto invoke = [&](uint64_t id, const QString& text) {
        const auto& items = bin.grid()->items();
        for (size_t index = 0; index < items.size(); ++index) {
            if (items[index].sequenceId != id) continue;
            bool triggered = false;
            QTimer pick;
            pick.setSingleShot(true);
            QObject::connect(&pick, &QTimer::timeout, [&] {
                for (auto* widget : QApplication::topLevelWidgets()) {
                    auto* menu = qobject_cast<QMenu*>(widget);
                    if (!menu || !menu->isVisible()) continue;
                    auto actions = menu->actions();
                    menu->close();
                    for (auto* action : actions) {
                        if (action->text() != text) continue;
                        action->trigger();
                        triggered = true;
                        return;
                    }
                }
            });
            pick.start(0);
            bin.grid()->itemContextMenu(static_cast<int>(index), QPoint(10, 10));
            return triggered;
        }
        return false;
    };
    ASSERT_TRUE(invoke(target->id(), "Duplicate Sequence"));
    ASSERT_EQ(project.sequenceCount(), 3u);
    auto* duplicate = project.sequence(2);
    ASSERT_TRUE(invoke(target->id(), "Delete Sequence"));
    for (int pass = 0; pass < 3; ++pass) {
        ASSERT_EQ(project.sequence(1), duplicate);
        ASSERT_TRUE(stack.undo());
        ASSERT_EQ(project.sequence(1), target);
        ASSERT_TRUE(stack.undo());
        EXPECT_EQ(project.sequenceCount(), 2u);
        ASSERT_TRUE(stack.redo());
        ASSERT_EQ(project.sequence(2), duplicate);
        ASSERT_TRUE(stack.redo());
    }
}

TEST_F(ProjectBinSequenceHistory, SameNamedIconsOpenTheirOwnSequences)
{
    project.addSequence("Duplicate");
    auto* target = project.addSequence("Duplicate");
    bin.refreshSequences();
    std::vector<size_t> opens;
    QObject::connect(&bin, &rt::ProjectBin::sequenceOpened, &bin,
                     [&opens](size_t index) { opens.push_back(index); });
    const auto& items = bin.grid()->items();
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].sequenceId != target->id()) continue;
        bin.grid()->itemDoubleClicked(static_cast<int>(i), {});
        break;
    }
    QApplication::processEvents();
    EXPECT_EQ(opens, (std::vector<size_t>{2}));
}

TEST_F(ProjectBinSequenceHistory, PendingDoubleClickFollowsIdentityOrDoesNothing)
{
    project.addSequence("Middle");
    auto* last = project.addSequence("Last");
    std::vector<size_t> opens;
    QObject::connect(&bin, &rt::ProjectBin::sequenceOpened, &bin,
                     [&opens](size_t index) { opens.push_back(index); });
    ASSERT_TRUE(selectSequence(2));
    tree->itemDoubleClicked(tree->currentItem(), 0);
    ASSERT_TRUE(selectSequence(1));
    QTest::keyClick(tree, Qt::Key_Delete);
    QApplication::processEvents();
    EXPECT_EQ(opens, (std::vector<size_t>{1}));
    ASSERT_EQ(project.sequence(1), last);
    ASSERT_TRUE(selectSequence(0));
    tree->itemDoubleClicked(tree->currentItem(), 0);
    QTest::keyClick(tree, Qt::Key_Delete);
    QApplication::processEvents();
    EXPECT_EQ(opens, (std::vector<size_t>{1}));
}

TEST_F(ProjectBinSequenceHistory, NewSequenceFromClipRestoresTabsTemplateAndClipIdentity)
{
    auto* active = project.addSequence("Active");
    project.setActiveSequence(1);
    project.setOpenSequenceIndices({1});
    project.defaultSettings().setResolution(1280, 720);
    project.defaultSettings().setFrameRate(25.0);
    bin.createSequenceFromMedia("still.png");
    ASSERT_EQ(project.sequenceCount(), 3u);
    auto* created = project.sequence(2);
    ASSERT_NE(created->track(0), nullptr);
    ASSERT_NE(created->track(0)->clip(0), nullptr);
    const auto clipId = created->track(0)->clip(0)->id();
    for (int pass = 0; pass < 3; ++pass) {
        EXPECT_EQ(project.timeline(), created);
        EXPECT_EQ(project.openSequenceIndices(), (std::vector<size_t>{1, 2}));
        EXPECT_EQ(project.defaultSettings().resolution().width, 1920u);
        ASSERT_TRUE(stack.undo());
        ASSERT_EQ(project.sequenceCount(), 2u);
        EXPECT_EQ(project.timeline(), active);
        EXPECT_EQ(project.openSequenceIndices(), (std::vector<size_t>{1}));
        EXPECT_EQ(project.defaultSettings().resolution().width, 1280u);
        EXPECT_DOUBLE_EQ(project.defaultSettings().frameRate(), 25.0);
        ASSERT_TRUE(stack.redo());
        ASSERT_EQ(project.sequenceCount(), 3u);
        ASSERT_EQ(project.sequence(2), created);
        EXPECT_EQ(created->track(0)->clip(0)->id(), clipId);
    }
}

} // namespace

TEST(ProjectBin, FilesOfType)
{
    rt::ProjectBin bin;

    std::vector<fs::path> files = {
        fs::path("a.mp4"),
        fs::path("b.mp4"),
        fs::path("c.png"),
        fs::path("d.wav"),
        fs::path("e.wav")
    };
    bin.addFiles(files);

    auto videos = bin.filesOfType(rt::MediaType::Video);
    EXPECT_EQ(videos.size(), 2u);

    auto audio = bin.filesOfType(rt::MediaType::Audio);
    EXPECT_EQ(audio.size(), 2u);

    auto images = bin.filesOfType(rt::MediaType::Image);
    EXPECT_EQ(images.size(), 1u);
}

TEST(ProjectBin, RemoveFile)
{
    rt::ProjectBin bin;
    bin.addFiles({fs::path("a.mp4"), fs::path("b.png")});
    EXPECT_EQ(bin.itemCount(), 2);

    EXPECT_TRUE(bin.removeFile(fs::path("a.mp4")));
    EXPECT_EQ(bin.itemCount(), 1);

    EXPECT_FALSE(bin.removeFile(fs::path("nonexistent.xyz")));
    EXPECT_EQ(bin.itemCount(), 1);
}

TEST(ProjectBin, ClearAll)
{
    rt::ProjectBin bin;
    bin.addFiles({fs::path("a.mp4"), fs::path("b.png"), fs::path("c.wav")});
    EXPECT_EQ(bin.itemCount(), 3);

    bin.clearAll();
    EXPECT_EQ(bin.itemCount(), 0);
}

TEST(ProjectBin, RelinkUpdatesAllMatchingBinReferencesOnly)
{
    rt::ProjectBin bin;
    const fs::path oldPath("offline/source.mov");
    const fs::path newPath("fixed/source.mov");
    bin.addFiles({oldPath, oldPath, fs::path("already/online.mov")});

    EXPECT_EQ(bin.replacePathReferences(oldPath, newPath), 2);

    const auto files = bin.allFiles();
    EXPECT_EQ(std::count(files.begin(), files.end(), newPath), 2);
    EXPECT_EQ(std::count(files.begin(), files.end(), oldPath), 0);
    EXPECT_EQ(std::count(files.begin(), files.end(),
                         fs::path("already/online.mov")), 1);
}

TEST(ProjectBin, ListSearchKeepsRowsAndSelection)
{
    rt::ProjectBin bin;
    bin.addFiles({fs::path("intro_clip.mp4"), fs::path("outro_clip.mp4"), fs::path("photo.png")});
    auto* tree = bin.findChild<rt::MediaDragTreeWidget*>();
    ASSERT_TRUE(bin.isListView());
    ASSERT_NE(tree, nullptr);
    ASSERT_EQ(tree->topLevelItemCount(), 3);
    auto* first = tree->topLevelItem(0);
    auto* other = tree->topLevelItem(1);
    tree->setCurrentItem(first);
    first->setSelected(true);
    bin.searchField()->setText(first->text(0).toUpper());
    ASSERT_EQ(tree->topLevelItemCount(), 3);
    EXPECT_FALSE(first->isHidden());
    EXPECT_TRUE(other->isHidden());
    bin.searchField()->clear();
    EXPECT_EQ(first, tree->topLevelItem(0));
    EXPECT_FALSE(other->isHidden());
    EXPECT_TRUE(first->isSelected());
}

TEST(ProjectBin, SearchCannotDeleteHiddenOrDeselectedCurrentItem)
{
    rt::Project project;
    rt::CommandStack stack;
    rt::ProjectBin bin;
    bin.setProject(&project);
    bin.setCommandStack(&stack);
    bin.addFiles({fs::path("intro.mp4"), fs::path("outro.mp4")});
    auto* tree = bin.findChild<rt::MediaDragTreeWidget*>();
    ASSERT_NE(tree, nullptr);
    auto* intro = tree->findItems("intro.mp4", Qt::MatchExactly).value(0);
    auto* outro = tree->findItems("outro.mp4", Qt::MatchExactly).value(0);
    ASSERT_NE(intro, nullptr);
    ASSERT_NE(outro, nullptr);
    tree->setCurrentItem(intro);
    ASSERT_TRUE(intro->isSelected());
    bin.searchField()->setText("outro");
    EXPECT_TRUE(intro->isHidden());
    EXPECT_FALSE(intro->isSelected());
    EXPECT_NE(tree->currentItem(), intro);
    EXPECT_FALSE(bin.copySelection());
    QTest::keyClick(tree, Qt::Key_Delete);
    ASSERT_EQ(bin.itemCount(), 2);
    EXPECT_FALSE(stack.canUndo());

    bin.searchField()->clear();
    tree->setCurrentItem(intro);
    tree->clearSelection();
    QTest::keyClick(tree, Qt::Key_Backspace);
    ASSERT_EQ(bin.itemCount(), 2);
    EXPECT_FALSE(stack.canUndo());

    tree->setCurrentItem(intro);
    intro->setSelected(true);
    outro->setSelected(true);
    bin.searchField()->setText("outro");
    EXPECT_FALSE(intro->isSelected());
    ASSERT_TRUE(outro->isSelected());
    EXPECT_EQ(tree->currentItem(), outro);
    QTest::keyClick(tree, Qt::Key_Delete);
    ASSERT_EQ(bin.itemCount(), 1);
    EXPECT_EQ(bin.allFiles().front(), fs::path("intro.mp4"));
    EXPECT_TRUE(stack.canUndo());
}

TEST(ProjectBin, SearchFieldFiltersGrid)
{
    rt::ProjectBin bin;
    bin.addFiles({
        fs::path("intro_clip.mp4"),
        fs::path("outro_clip.mp4"),
        fs::path("photo.png")
    });

    EXPECT_EQ(bin.grid()->visibleItemCount(), 3);

    bin.searchField()->setText("clip");
    EXPECT_EQ(bin.grid()->visibleItemCount(), 2);

    bin.searchField()->setText("intro");
    EXPECT_EQ(bin.grid()->visibleItemCount(), 1);

    bin.searchField()->clear();
    EXPECT_EQ(bin.grid()->visibleItemCount(), 3);
}

TEST(ProjectBin, ZoomSliderAffectsGrid)
{
    rt::ProjectBin bin;

    int baseWidth = bin.grid()->cellWidth();

    bin.zoomSlider()->setValue(200); // 2x zoom
    EXPECT_GT(bin.grid()->cellWidth(), baseWidth);

    bin.zoomSlider()->setValue(50); // 0.5x zoom
    EXPECT_LT(bin.grid()->cellWidth(), baseWidth);
}

TEST(ProjectBin, DoubleClickSignal)
{
    rt::ProjectBin bin;
    bin.addFiles({fs::path("video.mp4")});

    QSignalSpy spy(&bin, &rt::ProjectBin::loadInSourceMonitor);

    // Simulate double-click via the grid signal
    emit bin.grid()->itemDoubleClicked(0, fs::path("video.mp4"));

    EXPECT_EQ(spy.count(), 1);
}

TEST(ProjectBin, SizeHint)
{
    rt::ProjectBin bin;
    QSize hint = bin.sizeHint();
    EXPECT_GT(hint.width(), 0);
    EXPECT_GT(hint.height(), 0);
}

// ═══════════════════════════════════════════════════════════════════════════
//  Placeholder color tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(ThumbnailGenerator, PlaceholderHasCorrectDimensions)
{
    rt::ThumbnailGenerator gen(1, 100, 75);
    auto thumb = gen.generateSync(fs::path("test.xyz"), 100);

    ASSERT_NE(thumb, nullptr);
    EXPECT_EQ(thumb->width, 100u);
    EXPECT_EQ(thumb->stride, 400u); // 100 * 4
    EXPECT_EQ(thumb->pixels.size(), 100u * 75u * 4u);
}

TEST(ThumbnailGenerator, PlaceholderPixelsNotAllZero)
{
    rt::ThumbnailGenerator gen(1, 80, 60);
    auto thumb = gen.generateSync(fs::path("test.xyz"), 80);

    ASSERT_NE(thumb, nullptr);
    ASSERT_FALSE(thumb->pixels.empty());

    // Check that not all pixels are zero (should be colored)
    bool allZero = std::all_of(thumb->pixels.begin(), thumb->pixels.end(),
                               [](uint8_t b) { return b == 0; });
    EXPECT_FALSE(allZero);
}
