/*
 * test_decoder.cpp — Tests for FrameCache and MediaPool
 *
 * Tests cover:
 *   - FrameCache: insert, lookup, LRU eviction, capacity, statistics
 *   - MediaPool: (decoder tests require actual video files, guarded)
 *
 * VideoDecoder open/decode tests are conditionally compiled when
 * ROUNDTABLE_HAS_FFMPEG is defined and a test video exists.
 */

#ifdef _MSC_VER
#  pragma warning(disable : 4996) // getenv — safe in test code
#endif

#include <gtest/gtest.h>

#include <cache/FrameCache.h>
#include <decode/VideoFrameMapping.h>
#include <playback/MediaPool.h>
#include <playback/FrameFallbackPolicy.h>
#include <decode/KeyframeIndex.h>
#include <playback/MediaPoolPrefetchInternal.h>
#include <playback/RequestTrail.h>

#ifdef ROUNDTABLE_HAS_FFMPEG
#include <decode/VideoDecoder.h>
#endif

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace rt;

#ifdef ROUNDTABLE_HAS_FFMPEG
TEST(MediaPool, ConcurrentExactRequestsSerializeScrubDecoderAndSwsContext)
{
    // A self-contained RGB source forces the same production sws_scale path
    // that crashed when export and preview entered one handle concurrently.
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = std::filesystem::temp_directory_path() /
        ("roundtable_concurrent_exact_" + std::to_string(stamp) + ".ppm");
    {
        std::ofstream file(path, std::ios::binary);
        ASSERT_TRUE(file.is_open());
        file << "P6\n256 128\n255\n";
        std::vector<uint8_t> rgb(256u * 128u * 3u);
        for (size_t i = 0; i < rgb.size(); i += 3) {
            rgb[i] = static_cast<uint8_t>((i / 3) & 0xff);
            rgb[i + 1] = 96;
            rgb[i + 2] = 192;
        }
        file.write(reinterpret_cast<const char*>(rgb.data()),
                   static_cast<std::streamsize>(rgb.size()));
        ASSERT_TRUE(file.good());
    }

    {
        MediaPool pool;
        const MediaHandle handle = pool.open(path);
        ASSERT_NE(handle, InvalidMedia);

        std::atomic<bool> start{false};
        std::atomic<int> failures{0};
        auto decodeExact = [&] {
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (int i = 0; i < 12; ++i) {
                auto frame = pool.getFrame(
                    handle, 0, ResolutionTier::Full,
                    /*scrubMode=*/true, /*forceExact=*/true);
                if (!frame || frame->width != 256 || frame->height != 128 ||
                    frame->stride != 256u * 4u || frame->pixels.empty()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        };

        std::thread preview(decodeExact);
        std::thread exportRender(decodeExact);
        start.store(true, std::memory_order_release);
        preview.join();
        exportRender.join();
        EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
    }

    std::error_code ec;
    std::filesystem::remove(path, ec);
    EXPECT_FALSE(ec) << ec.message();
}
#endif

// ─── Helper ─────────────────────────────────────────────────────────────────

static std::shared_ptr<CachedFrame> makeFrame(uint64_t mediaId, int64_t frameNum,
                                                uint32_t w = 64, uint32_t h = 64)
{
    auto f = std::make_shared<CachedFrame>();
    f->mediaId     = mediaId;
    f->frameNumber = frameNum;
    f->width       = w;
    f->height      = h;
    f->stride      = w * 4;
    f->tier        = ResolutionTier::Full;
    f->isKeyframe  = (frameNum % 30 == 0);
    f->timestamp   = frameNum / 30.0;
    f->pixels.resize(static_cast<size_t>(w) * h * 4, 0xAA); // BGRA
    return f;
}

// ═════════════════════════════════════════════════════════════════════════════
//  FrameCache tests
// ═════════════════════════════════════════════════════════════════════════════

TEST(FrameCache, InsertAndLookup)
{
    FrameCache cache(1024 * 1024); // 1 MB
    auto frame = makeFrame(1, 0);
    cache.put(frame);

    auto result = cache.get(1, 0);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->mediaId, 1u);
    EXPECT_EQ(result->frameNumber, 0);
    EXPECT_EQ(result->width, 64u);
    EXPECT_EQ(result->height, 64u);
}

TEST(FrameCache, CacheMiss)
{
    FrameCache cache(1024 * 1024);
    auto result = cache.get(1, 0);
    EXPECT_EQ(result, nullptr);
}

TEST(FrameCache, MultipleFrames)
{
    FrameCache cache(1024 * 1024);

    for (int64_t i = 0; i < 10; ++i) {
        cache.put(makeFrame(1, i));
    }

    EXPECT_EQ(cache.frameCount(), 10u);

    for (int64_t i = 0; i < 10; ++i) {
        auto result = cache.get(1, i);
        ASSERT_NE(result, nullptr);
        EXPECT_EQ(result->frameNumber, i);
    }
}

TEST(FrameCache, LRU_Eviction)
{
    // Each frame is 64*64*4 = 16384 bytes + sizeof(CachedFrame) overhead.
    // Set capacity to hold ~3 frames.
    size_t frameSize = 64 * 64 * 4 + sizeof(CachedFrame) + 64; // generous estimate
    FrameCache cache(frameSize * 3);

    cache.put(makeFrame(1, 0)); // oldest
    cache.put(makeFrame(1, 1));
    cache.put(makeFrame(1, 2)); // newest

    // All 3 should be present
    EXPECT_NE(cache.get(1, 0), nullptr);
    EXPECT_NE(cache.get(1, 1), nullptr);
    EXPECT_NE(cache.get(1, 2), nullptr);

    // Adding a 4th should evict the least recently used
    // After the gets above, LRU order is: 2 (most recent get), 1, 0
    // Actually the last get was for frame 2, then 1, then 0 was gotten first.
    // After gets: 0 → 1 → 2, so LRU order front→back: 2, 1, 0
    // Wait, we get 0, then 1, then 2. Each get promotes to front.
    // After get(0): front=[0], back=[]
    // After get(1): front=[1,0], ... 
    // After get(2): front=[2,1,0]
    // So 0 is LRU (back). Adding frame 3 should evict frame 0.
    cache.put(makeFrame(1, 3));

    EXPECT_EQ(cache.get(1, 0), nullptr);  // evicted
    EXPECT_NE(cache.get(1, 1), nullptr);
    EXPECT_NE(cache.get(1, 2), nullptr);
    EXPECT_NE(cache.get(1, 3), nullptr);
}

// A GPU-resident frame: no CPU pixels, pins a texture via gpuTextureOwner.
static std::shared_ptr<CachedFrame> makeGpuFrame(uint64_t mediaId, int64_t frameNum)
{
    auto f = std::make_shared<CachedFrame>();
    f->mediaId     = mediaId;
    f->frameNumber = frameNum;
    f->width       = 64;
    f->height      = 64;
    f->tier        = ResolutionTier::Full;
    f->gpuReady    = true;
    f->gpuTextureOwner = std::make_shared<int>(0);
    return f;
}

// The entry cap bounds texture-pinning entries only. It used to count every
// entry, so pinned stills + CPU frames filled it and every new insert evicted
// a freshly prefetched frame (perf_log: frameN=169/168 at 110 MB of 1 GB,
// 6-10% of playback frames held).
TEST(FrameCache, EntryCapCountsOnlyGpuOwnedFrames)
{
    FrameCache cache(64 * 1024 * 1024);
    cache.setMaxEntries(2);

    for (int64_t i = 0; i < 5; ++i) cache.put(makeFrame(1, i));   // CPU
    EXPECT_EQ(cache.frameCount(), 5u);          // bytes fit: none evicted

    for (int64_t i = 0; i < 4; ++i) cache.put(makeGpuFrame(2, i));
    EXPECT_EQ(cache.gpuCoOwnedCount(), 2u);     // GPU cap enforced
    for (int64_t i = 0; i < 5; ++i)             // GPU pressure spares CPU frames
        EXPECT_NE(cache.get(1, i), nullptr) << i;
    EXPECT_NE(cache.get(2, 3), nullptr);        // newest GPU frames kept
    EXPECT_NE(cache.get(2, 2), nullptr);
}

// A GPU-decoded frame keeps its texture through lazyReadback after the
// compositor hands gpuTextureOwner to GpuTextureCache and resets it. Those
// entries escaped the cap and VRAM grew to 23.6 GB (perf_log 2026-10-12).
TEST(FrameCache, EntryCapCountsHandedOverGpuFrames)
{
    FrameCache cache(64 * 1024 * 1024);
    cache.setMaxEntries(2);
    for (int64_t i = 0; i < 6; ++i) {
        auto f = makeGpuFrame(3, i);
        f->gpuTextureOwner.reset();   // handed over; still gpuReady
        cache.put(f);
    }
    EXPECT_EQ(cache.frameCount(), 2u);
    EXPECT_EQ(cache.gpuCoOwnedCount(), 2u);

    // A pinned GPU still never counts and is never evicted.
    auto still = makeGpuFrame(4, 0);
    still->pinned = true;
    cache.put(still);
    cache.put(makeGpuFrame(3, 6));
    EXPECT_NE(cache.get(4, 0), nullptr);
    EXPECT_EQ(cache.gpuCoOwnedCount(), 2u);
}

TEST(FrameCache, VramPressureEvictionCountsTextureBytes)
{
    FrameCache cache(64 * 1024 * 1024);
    for (int64_t i = 0; i < 4; ++i) cache.put(makeGpuFrame(5, i));  // 64x64
    // One 64x64 BGRA texture is 16 KB: asking for 16 KB frees one frame,
    // not every GPU frame (CPU bytes per entry are only a few hundred).
    EXPECT_EQ(cache.evictGpuCoOwned(64 * 64 * 4), 64u * 64u * 4u);
    EXPECT_EQ(cache.frameCount(), 3u);
}

TEST(FrameCache, CountsFramesEvictedBeforeUse)
{
    const size_t frameSize = 64 * 64 * 4 + sizeof(CachedFrame) + 64;
    FrameCache cache(frameSize * 2);
    cache.put(makeFrame(1, 0));
    cache.put(makeFrame(1, 1));
    ASSERT_NE(cache.get(1, 1), nullptr);   // 1 is read, 0 never is
    cache.put(makeFrame(1, 2));            // evicts 0 (LRU, unread)
    cache.put(makeFrame(1, 3));            // evicts 1 (read)
    const auto stats = cache.stats();
    EXPECT_EQ(stats.evictionCount, 2u);
    EXPECT_EQ(stats.evictedUnusedCount, 1u);
}

TEST(FrameCache, EvictMedia)
{
    FrameCache cache(1024 * 1024);

    cache.put(makeFrame(1, 0));
    cache.put(makeFrame(1, 1));
    cache.put(makeFrame(2, 0));
    cache.put(makeFrame(2, 1));

    EXPECT_EQ(cache.frameCount(), 4u);

    cache.evictMedia(1);

    EXPECT_EQ(cache.frameCount(), 2u);
    EXPECT_EQ(cache.get(1, 0), nullptr);
    EXPECT_EQ(cache.get(1, 1), nullptr);
    EXPECT_NE(cache.get(2, 0), nullptr);
    EXPECT_NE(cache.get(2, 1), nullptr);
}

TEST(FrameCache, Clear)
{
    FrameCache cache(1024 * 1024);

    for (int64_t i = 0; i < 5; ++i) {
        cache.put(makeFrame(1, i));
    }

    EXPECT_EQ(cache.frameCount(), 5u);
    cache.clear();
    EXPECT_EQ(cache.frameCount(), 0u);
    EXPECT_EQ(cache.memoryUsed(), 0u);
}

TEST(FrameCache, ResolutionTiers)
{
    FrameCache cache(64 * 1024 * 1024); // 64 MB — enough for HD frames

    auto full = makeFrame(1, 0, 1920, 1080);
    full->tier = ResolutionTier::Full;

    auto half = makeFrame(1, 0, 960, 540);
    half->tier = ResolutionTier::Half;

    cache.put(full);
    cache.put(half);

    // Both should coexist — different tier = different cache key
    EXPECT_NE(cache.get(1, 0, ResolutionTier::Full), nullptr);
    EXPECT_NE(cache.get(1, 0, ResolutionTier::Half), nullptr);
    EXPECT_EQ(cache.get(1, 0, ResolutionTier::Quarter), nullptr);

    EXPECT_EQ(cache.frameCount(), 2u);
}

TEST(FrameCache, ResolutionTierDimensionsAreSourceRelative)
{
    const auto full = resolutionTierDimensions(
        1920, 10919, ResolutionTier::Full);
    EXPECT_EQ(full.width, 1920);
    EXPECT_EQ(full.height, 10919);

    const auto half = resolutionTierDimensions(
        1920, 10919, ResolutionTier::Half);
    EXPECT_EQ(half.width, 960);
    EXPECT_EQ(half.height, 5458);

    const auto quarter = resolutionTierDimensions(
        1920, 10919, ResolutionTier::Quarter);
    EXPECT_EQ(quarter.width, 480);
    EXPECT_EQ(quarter.height, 2728);
}

TEST(FrameCache, Statistics)
{
    FrameCache cache(1024 * 1024);

    cache.put(makeFrame(1, 0));

    (void)cache.get(1, 0); // hit
    (void)cache.get(1, 0); // hit
    (void)cache.get(1, 1); // miss

    auto s = cache.stats();
    EXPECT_EQ(s.hitCount, 2u);
    EXPECT_EQ(s.missCount, 1u);
    EXPECT_EQ(s.frameCount, 1u);
    EXPECT_GT(s.memoryUsed, 0u);
    EXPECT_NEAR(s.hitRate(), 2.0 / 3.0, 1e-9);
}

// FrameCache::put is FIRST-DECODE-WINS for duplicate keys: NVDEC and the
// software decoder render H.264 with subtly different RGB, and replacing
// the cached frame when both pipelines raced caused visible flicker on
// dark areas (see the comment in FrameCache::put).  A duplicate put keeps
// the original pixels and just promotes the entry to MRU.
TEST(FrameCache, DuplicateInsertKeepsFirst)
{
    FrameCache cache(1024 * 1024);

    auto f1 = makeFrame(1, 0);
    f1->pixels[0] = 0x11;
    cache.put(f1);

    auto f2 = makeFrame(1, 0);
    f2->pixels[0] = 0x22;
    cache.put(f2);

    EXPECT_EQ(cache.frameCount(), 1u);
    auto result = cache.get(1, 0);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->pixels[0], 0x11);  // first decode wins
}

TEST(FrameCache, OversizedFrameRejected)
{
    // Capacity smaller than a single frame
    FrameCache cache(100);

    auto frame = makeFrame(1, 0); // 64*64*4 = 16KB
    cache.put(frame);

    // Should not be cached (too large)
    EXPECT_EQ(cache.frameCount(), 0u);
    EXPECT_EQ(cache.get(1, 0), nullptr);
}

TEST(FrameCache, SetCapacityShrink)
{
    size_t frameSize = 64 * 64 * 4 + sizeof(CachedFrame) + 64;
    FrameCache cache(frameSize * 5);

    for (int64_t i = 0; i < 5; ++i) {
        cache.put(makeFrame(1, i));
    }
    EXPECT_EQ(cache.frameCount(), 5u);

    // Shrink to hold ~2 frames
    cache.setCapacity(frameSize * 2);

    EXPECT_LE(cache.frameCount(), 2u);
    EXPECT_LE(cache.memoryUsed(), frameSize * 2);
}

TEST(FrameCache, Contains)
{
    FrameCache cache(1024 * 1024);
    cache.put(makeFrame(1, 5));

    EXPECT_TRUE(cache.contains(1, 5));
    EXPECT_FALSE(cache.contains(1, 6));
    EXPECT_FALSE(cache.contains(2, 5));
}

// ═════════════════════════════════════════════════════════════════════════════
//  MediaPool tests (basic — no real video files)
// ═════════════════════════════════════════════════════════════════════════════

TEST(MediaPool, DefaultConstruction)
{
    MediaPool pool;
    EXPECT_EQ(pool.openCount(), 0u);
}

TEST(MediaPool, OpenNonexistentFile)
{
    MediaPool pool;
    // Explicit std::string — a raw literal is ambiguous between the
    // std::filesystem::path and UTF-8 std::string overloads of open().
    auto handle = pool.open(std::string("nonexistent_test_file.mp4"));
    EXPECT_EQ(handle, InvalidMedia);
    EXPECT_EQ(pool.openCount(), 0u);
}

TEST(MediaPool, RejectsVirtualSourceUrisWithoutOpeningAFile)
{
    MediaPool pool;

    EXPECT_EQ(pool.open(std::string("spine:character/outfit/idle")), InvalidMedia);
    EXPECT_EQ(pool.open(std::string("puppet:character/pose")), InvalidMedia);
    EXPECT_TRUE(pool.openMediaPaths().empty());
}

TEST(MediaPool, IsValidInvalidHandle)
{
    MediaPool pool;
    EXPECT_FALSE(pool.isValid(0));
    EXPECT_FALSE(pool.isValid(42));
}

TEST(MediaPool, CloseAll)
{
    MediaPool pool;
    pool.closeAll();
    EXPECT_EQ(pool.openCount(), 0u);
}

TEST(MediaPool, SlowRetimeExactEndpointsBypassLastGoodAntiRewind)
{
    constexpr MediaHandle kHandle = 42;
    auto cache = std::make_shared<FrameCache>(1024 * 1024);
    cache->put(makeFrame(kHandle, 0));
    cache->put(makeFrame(kHandle, 1));
    MediaPool pool(cache);

    VideoClip clip;
    clip.setTimelineIn(0);
    clip.setSourceIn(0);
    clip.setSpeed(0.25);
    clip.setSourceFps(24.0);
    clip.setDuration(48000);

    // Fetching the upper endpoint establishes frame 1 as ordinary playback's
    // last-good frame. Its anti-rewind policy then intentionally substitutes
    // frame 1 for a repeated request of frame 0.
    ASSERT_EQ(pool.tryGetFrame(kHandle, 1)->frameNumber, 1);
    ASSERT_EQ(pool.tryGetFrame(kHandle, 0)->frameNumber, 1);

    std::shared_ptr<CachedFrame> heldLower;
    std::shared_ptr<CachedFrame> heldUpper;
    for (const int64_t tick : {int64_t(2000), int64_t(4000), int64_t(6000)}) {
        const auto mapped = mapTickToSourceFrame(clip, tick, nullptr);
        ASSERT_EQ(mapped.lowerFrame, 0);
        ASSERT_EQ(mapped.upperFrame, 1);

        heldLower = pool.tryGetExactFrame(kHandle, mapped.lowerFrame);
        heldUpper = pool.tryGetExactFrame(kHandle, mapped.upperFrame);
        ASSERT_NE(heldLower, nullptr);
        ASSERT_NE(heldUpper, nullptr);
        EXPECT_EQ(heldLower->frameNumber, mapped.lowerFrame);
        EXPECT_EQ(heldUpper->frameNumber, mapped.upperFrame);
    }

    // Endpoint ownership is held by the layer through GPU submission even if
    // the CPU cache evicts the keys in the meantime.
    cache->evictMedia(kHandle);
    ASSERT_NE(heldLower, nullptr);
    ASSERT_NE(heldUpper, nullptr);
    EXPECT_EQ(heldLower->frameNumber, 0);
    EXPECT_EQ(heldUpper->frameNumber, 1);
}

TEST(MediaPool, DistantForwardSeekDoesNotReturnLastGoodFrame)
{
    constexpr MediaHandle kHandle = 43;
    auto cache = std::make_shared<FrameCache>(1024 * 1024);
    cache->put(makeFrame(kHandle, 10));
    MediaPool pool(cache);

    // Establish an ordinary playback last-good frame, then jump well beyond
    // the bounded fallback window with no decoded frame at the destination.
    ASSERT_EQ(pool.tryGetFrame(kHandle, 10)->frameNumber, 10);
    EXPECT_EQ(pool.tryGetFrame(
        kHandle, 10 + kMaxPlaybackFallbackDistanceFrames + 100), nullptr);
}

TEST(MediaPool, DistantTimelineSeekIsNotACompositeHold)
{
    constexpr int64_t kOldTick = (15 * 60 + 21) * kTicksPerSecond;
    constexpr int64_t kNewTick = (17 * 60 + 54) * kTicksPerSecond;
    EXPECT_FALSE(isNearbyPlaybackCompositeTick(kNewTick, kOldTick));
    EXPECT_TRUE(isNearbyPlaybackCompositeTick(
        kOldTick + kMaxPlaybackCompositeHoldTicks, kOldTick));
}

TEST(MediaPoolPrefetch, StrideTwoBothMissingQueuesAdjacentExactPair)
{
    constexpr MediaHandle kHandle = 77;
    constexpr int64_t kLower = 100;
    constexpr int64_t kUpper = kLower + 1;
    std::deque<PrefetchTask> queue;

    // Simulate the ordinary 60 fps source / 30 fps project queue. Both
    // endpoints are absent from cache, but stride-two lookahead only queued
    // N, N+2, N+4... and therefore omitted N+1.
    for (int i = 0; i < 32; ++i) {
        PrefetchTask task;
        task.handle = kHandle;
        task.frameNumber = kLower + static_cast<int64_t>(i) * 2;
        task.tier = ResolutionTier::Full;
        task.info.frameCount = 1000;
        task.info.fps = 60.0;
        queue.push_back(std::move(task));
    }
    ASSERT_FALSE(std::any_of(queue.begin(), queue.end(), [](const auto& task) {
        return task.frameNumber == kUpper;
    }));

    PrefetchTask lower;
    lower.handle = kHandle;
    lower.frameNumber = kLower;
    lower.tier = ResolutionTier::Full;
    lower.info.frameCount = 1000;
    lower.info.fps = 60.0;
    PrefetchTask upper = lower;
    upper.frameNumber = kUpper;

    // N is promoted from ordinary lookahead and N+1 is independently merged
    // despite the queue already being full. The pair remains bounded.
    EXPECT_FALSE(prefetch_detail::mergeExactTask(queue, lower, 32));
    EXPECT_TRUE(prefetch_detail::mergeExactTask(queue, upper, 32));
    EXPECT_LE(queue.size(), 32u);
    ASSERT_GE(queue.size(), 2u);
    EXPECT_EQ(queue[0].frameNumber, kLower);
    EXPECT_EQ(queue[1].frameNumber, kUpper);

    const auto exactQueued = [&](int64_t frameNumber) {
        return std::any_of(queue.begin(), queue.end(), [&](const auto& task) {
            return task.handle == kHandle && task.frameNumber == frameNumber &&
                   task.tier == ResolutionTier::Full && task.urgent &&
                   task.exactRequest;
        });
    };
    EXPECT_TRUE(exactQueued(kLower));
    EXPECT_TRUE(exactQueued(kUpper));

    // A normal fallback request may rebuild decode-ahead immediately after
    // the pair is queued. Exact endpoints are not replaceable by that pass.
    queue.erase(std::remove_if(queue.begin(), queue.end(), [&](const auto& task) {
        return prefetch_detail::replaceableByDecodeAheadRebuild(
            task, kHandle, kLower);
    }), queue.end());
    EXPECT_TRUE(exactQueued(kLower));
    EXPECT_TRUE(exactQueued(kUpper));
    EXPECT_EQ(queue.size(), 2u);
}

TEST(MediaPoolPrefetch, RebuildPrunesOtherFilesOnlyBehindTheirOwnPlayhead)
{
    // A rebuild for a clip trimmed deep into its source (frame 5000) used to
    // compare another file's queued frames to 5000 and drop them all.
    constexpr MediaHandle kRebuilding = 1;
    constexpr MediaHandle kOther = 2;
    PrefetchTask other;
    other.handle = kOther;
    other.frameNumber = 100;

    // The other file's own playhead is at 100: its frame is still ahead.
    EXPECT_FALSE(prefetch_detail::replaceableByDecodeAheadRebuild(
        other, kRebuilding, /*taskFilePlayhead=*/100));
    // Once that file's playhead has moved well past, the frame is stale.
    EXPECT_TRUE(prefetch_detail::replaceableByDecodeAheadRebuild(
        other, kRebuilding, /*taskFilePlayhead=*/200));
    // The rebuilding file's own decode-ahead is always replaced.
    other.handle = kRebuilding;
    EXPECT_TRUE(prefetch_detail::replaceableByDecodeAheadRebuild(
        other, kRebuilding, /*taskFilePlayhead=*/0));
}

TEST(MediaPoolPrefetch, AllIntraFilesSeekInsteadOfDecodingWhatLiesBetween)
{
    // One scrub step on 4K ProRes 422 decoded up to 150 pictures: 5 seconds.
    using prefetch_detail::seekForForwardJump;
    VideoStreamInfo proRes;
    proRes.allIntra = true;
    EXPECT_FALSE(seekForForwardJump(proRes, 100, 101, /*frameThreaded=*/false, false));
    for (const int64_t target : {102, 110, 249, 5000})
        EXPECT_TRUE(seekForForwardJump(proRes, 100, target, false, false)) << target;
    // Frame threads have the next few pictures under way: a sped-up clip
    // takes them as they come instead of restarting for every picture.
    EXPECT_FALSE(seekForForwardJump(proRes, 100, 102, /*frameThreaded=*/true, false));
    EXPECT_FALSE(seekForForwardJump(proRes, 100, 108, true, false));
    EXPECT_TRUE(seekForForwardJump(proRes, 100, 109, true, false));

    // Long GOP without a keyframe list decodes on, up to the limit; with one
    // it seeks across a keyframe, unless that means reopening the decoder.
    VideoStreamInfo longGop;
    EXPECT_FALSE(seekForForwardJump(longGop, 100, 250, false, false));
    EXPECT_TRUE(seekForForwardJump(longGop, 100, 251, false, false));
    longGop.containerFormat = "mxf";
    longGop.codecName = "h264";
    EXPECT_FALSE(seekForForwardJump(longGop, 100, 132, false, false));
    EXPECT_TRUE(seekForForwardJump(longGop, 100, 167, false, false));
    EXPECT_FALSE(seekForForwardJump(longGop, 100, 167, true, true));
    longGop.isVFR = true;
    EXPECT_FALSE(seekForForwardJump(longGop, 100, 167, false, false));
    longGop.isVFR = false;
    longGop.keyframes = std::make_shared<const KeyframeIndex>(
        KeyframeIndex::fromFrames({0, 60, 120, 180}));
    EXPECT_FALSE(seekForForwardJump(longGop, 100, 118, false, false));
    EXPECT_TRUE(seekForForwardJump(longGop, 100, 121, false, false));
    EXPECT_FALSE(seekForForwardJump(longGop, 100, 121, false, /*reopensToSeek=*/true));
}

TEST(MediaPoolPrefetch, OnlySingleFrameStepsCountAsSlowHardwareFrames)
{
    using prefetch_detail::isSlowHardwareStep;
    constexpr auto kHalf = ResolutionTier::Half;
    // A 2.4 s forward jump on 1080p NVDEC (perf_log 2026-10-12, 'bkg
    // loop.mp4') is many pictures, not one slow frame.
    EXPECT_FALSE(isSlowHardwareStep(true, /*singleFrameStep=*/false, kHalf,
                                    1920, 1080, 2359.0, false));
    EXPECT_TRUE(isSlowHardwareStep(true, true, kHalf, 1920, 1080, 250.0, false));
    // Unchanged rules: fast frames, software, Full tier, packed alpha and
    // sub-1080p sources never count.
    EXPECT_FALSE(isSlowHardwareStep(true, true, kHalf, 1920, 1080, 20.0, false));
    EXPECT_FALSE(isSlowHardwareStep(false, true, kHalf, 1920, 1080, 250.0, false));
    EXPECT_FALSE(isSlowHardwareStep(true, true, ResolutionTier::Full,
                                    1920, 1080, 250.0, false));
    EXPECT_FALSE(isSlowHardwareStep(true, true, kHalf, 1920, 1080, 250.0, true));
    EXPECT_FALSE(isSlowHardwareStep(true, true, kHalf, 1280, 720, 250.0, false));
}

TEST(MediaPoolPrefetch, ReleasesIdleDecodersOldestFirstKeepingWarmOnes)
{
    using namespace std::chrono_literals;
    using prefetch_detail::idleDecodersToRelease;
    const auto now = std::chrono::steady_clock::now();
    // Handles 1-3 idle 20/10/6 s, 4 used just now.
    const std::vector<std::pair<MediaHandle, std::chrono::steady_clock::time_point>>
        lastUsed{{3, now - 6s}, {1, now - 20s}, {4, now}, {2, now - 10s}};

    // Keep 2 warm: the two oldest idle ones go, oldest first.
    EXPECT_EQ(idleDecodersToRelease(lastUsed, now, 5s, 2),
              (std::vector<MediaHandle>{1, 2}));
    // Keep 1: every decoder idle past the limit goes; the busy one stays.
    EXPECT_EQ(idleDecodersToRelease(lastUsed, now, 5s, 1),
              (std::vector<MediaHandle>{1, 2, 3}));
    // Nothing idle long enough.
    EXPECT_TRUE(idleDecodersToRelease(lastUsed, now, 30s, 0).empty());
    // Already at the warm count.
    EXPECT_TRUE(idleDecodersToRelease(lastUsed, now, 5s, 4).empty());
}

TEST(MediaPoolPrefetch, QueueOrderMeasuresEachFileFromItsOwnPlayhead)
{
    // File A plays at frame 100, file B (trimmed) at frame 5000. Each one's
    // next frame is 1 away from its own playhead, so they interleave instead
    // of A's whole lookahead outranking B's next frame (pool-wide distance
    // from 5000 put every A frame ~4900 away).
    EXPECT_EQ(prefetch_detail::frameDistanceFromPlayhead(101, 100), 1);
    EXPECT_EQ(prefetch_detail::frameDistanceFromPlayhead(5001, 5000), 1);
    EXPECT_LT(prefetch_detail::frameDistanceFromPlayhead(5001, 5000),
              prefetch_detail::frameDistanceFromPlayhead(130, 100));
    // A file never requested sorts after everything, without overflow.
    EXPECT_EQ(prefetch_detail::frameDistanceFromPlayhead(0, INT64_MIN + 4),
              INT64_MAX);
}

// ── Frames playback is past (RequestTrail.h) ───────────────────────────────

namespace {

/// Requests at 60 frames per second, with times counted in frames.
struct Playback
{
    static constexpr double kRate = 60.0;

    static RequestTrail::Clock::duration span(double frames)
    {
        return std::chrono::duration_cast<RequestTrail::Clock::duration>(
            std::chrono::duration<double>(frames / kRate));
    }
    RequestTrail::Clock::time_point at(double time) const { return start + span(time); }

    void ask(int64_t frame, double time) { trail.note(frame, at(time)); }
    bool hasPassed(int64_t frame, double now) const
    {
        return trail.hasPassed(frame, at(now), kRate);
    }
    bool willHavePassed(int64_t frame, double now, double lead) const
    {
        return trail.willHavePassed(frame, at(now), span(lead), kRate);
    }

    RequestTrail trail;
    RequestTrail::Clock::time_point start{std::chrono::hours(1)};
};

} // namespace

TEST(RequestTrail, PlaybackIsPastTheFramesItCameBy)
{
    Playback playback;
    for (int i = 0; i < 5; ++i) playback.ask(100 + i, i);
    EXPECT_TRUE(playback.hasPassed(103, 4.5));
    EXPECT_FALSE(playback.hasPassed(104, 4.5));   // the one it is at
    EXPECT_FALSE(playback.hasPassed(105, 4.5));
    // Behind it, but it never came by: being warmed up for a cut back to it.
    EXPECT_FALSE(playback.hasPassed(80, 4.5));
    // Too long ago to say.
    EXPECT_FALSE(playback.hasPassed(103, 30.0));
}

TEST(RequestTrail, SkipsAheadByTheTimeADecodeTakes)
{
    Playback playback;
    for (int i = 0; i < 5; ++i) playback.ask(100 + i, i);
    // Half a frame after it asked for 104, with decodes taking 2.2 frames:
    // done when playback has just moved from 106 on to 107.
    EXPECT_TRUE(playback.willHavePassed(105, 4.5, 2.2));
    EXPECT_TRUE(playback.willHavePassed(106, 4.5, 2.2));
    EXPECT_FALSE(playback.willHavePassed(107, 4.5, 2.2));
    // A fast decoder skips nothing.
    EXPECT_FALSE(playback.willHavePassed(105, 4.5, 0.3));
}

TEST(RequestTrail, OnlySteadyForwardPlaybackCounts)
{
    Playback paused;                       // played, then stopped at 104
    for (int i = 0; i < 5; ++i) paused.ask(100 + i, i);
    for (int i = 5; i < 10; ++i) paused.ask(104, i);
    EXPECT_FALSE(paused.hasPassed(104, 9.0));
    EXPECT_FALSE(paused.willHavePassed(105, 9.0, 0.9));

    Playback started;
    started.ask(100, 0);
    EXPECT_FALSE(started.willHavePassed(100, 5.0, 5.0));

    Playback reversed;
    for (int i = 0; i < 5; ++i) reversed.ask(104 - i, i);
    EXPECT_FALSE(reversed.hasPassed(102, 4.0));
    EXPECT_FALSE(reversed.willHavePassed(99, 4.0, 3.0));

    EXPECT_FALSE(Playback{}.willHavePassed(0, 0.0, 10.0));
}

TEST(RequestTrail, WaitsForTheClipThatIsFurtherBehind)
{
    Playback playback;                     // two clips of one file on screen
    for (int i = 0; i < 5; ++i) {
        playback.ask(100 + i, i);
        playback.ask(110 + i, i);
    }
    EXPECT_TRUE(playback.hasPassed(102, 4.0));
    EXPECT_FALSE(playback.hasPassed(112, 4.0));
    EXPECT_FALSE(playback.willHavePassed(115, 4.0, 2.0));
}

TEST(RequestTrail, ACutInsideTheFileIsNotSpeed)
{
    Playback playback;
    for (int i = 0; i < 3; ++i) playback.ask(100 + i, i);
    for (int i = 3; i < 5; ++i) playback.ask(137 + i, i);   // 140, 141
    EXPECT_FALSE(playback.willHavePassed(145, 4.0, 2.0));
}

// ── Decode-ahead plan for sped-up clips (DecodeAheadPlan.h) ────────────────

TEST(DecodeAheadPlan, NormalSpeedIsEveryFrame)
{
    DecodeAheadRate rate;   // step 1, no anchor
    EXPECT_EQ(plannedDecodeAheadFrames(rate, 10, 4),
              (std::vector<int64_t>{10, 11, 12, 13}));
    rate.step = 1.05;       // below the strided threshold: still dense
    EXPECT_EQ(plannedDecodeAheadFrames(rate, 10, 2),
              (std::vector<int64_t>{10, 11}));
}

TEST(DecodeAheadPlan, FourTimesSpeedFetchesOnlyShownFrames)
{
    DecodeAheadRate rate;
    rate.step = 4.0;
    rate.anchorFrame = 100;
    rate.anchorPos = 100.0;
    EXPECT_EQ(plannedDecodeAheadFrames(rate, 100, 3),
              (std::vector<int64_t>{100, 104, 108}));
    // Top-up asks from the frame after the one on screen.
    EXPECT_EQ(plannedDecodeAheadFrames(rate, 101, 2),
              (std::vector<int64_t>{104, 108}));
    // A request behind the anchor (seek back) starts at itself.
    EXPECT_EQ(plannedDecodeAheadFrames(rate, 20, 2),
              (std::vector<int64_t>{20, 24}));
}

// The plan must name EXACTLY the frames the renderer will request at each
// upcoming sequence frame — otherwise decode-ahead caches frames nobody asks
// for and the shown ones miss.  Checked against the real mapper.
TEST(DecodeAheadPlan, MatchesTheRenderMappingAtFractionalSpeeds)
{
    constexpr double kFps = 30.0;   // source == sequence fps
    constexpr int64_t kTicksPerFrame = kTicksPerSecond / 30;
    for (const double speed : {4.0, 2.5, 1.5}) {
        for (const bool temporal : {false, true}) {
            SCOPED_TRACE(::testing::Message() << speed << "x temporal=" << temporal);
            VideoClip clip;
            clip.setTimelineIn(0);
            clip.setSourceIn(0);
            clip.setSpeed(speed);
            clip.setSourceFps(kFps);
            clip.setDuration(kTicksPerSecond * 60);

            const int64_t t0 = 7 * kTicksPerFrame;
            const auto m0 = mapTickToSourceFrame(clip, t0, nullptr);
            const auto wantsBoth = [&](const MappedSourceFrame& m) {
                return temporal && m.blendPhase > 0.000001 &&
                       m.lowerFrame != m.upperFrame;
            };
            const int64_t requested = wantsBoth(m0) ? m0.lowerFrame : m0.frame;

            constexpr int kShown = 20;
            std::vector<int64_t> expected;
            for (int k = 0; k < kShown; ++k) {
                const auto m = mapTickToSourceFrame(
                    clip, t0 + k * kTicksPerFrame, nullptr);
                const std::vector<int64_t> need = temporal
                    ? (wantsBoth(m) ? std::vector<int64_t>{m.lowerFrame, m.upperFrame}
                                    : std::vector<int64_t>{m.lowerFrame})
                    : std::vector<int64_t>{m.frame};
                for (const int64_t f : need)
                    if (expected.empty() || f > expected.back())
                        expected.push_back(f);
            }

            DecodeAheadRate rate;
            rate.step = speed;              // (speed x 30 fps) / 30 fps
            rate.anchorFrame = requested;
            rate.anchorPos = m0.position;
            rate.bothNeighbours = temporal;
            auto plan = plannedDecodeAheadFrames(rate, requested, kShown);
            EXPECT_EQ(plan, expected);
        }
    }
}

// ── Keyframe-only fast playback (KeyframeIndex.h) ──────────────────────────

TEST(KeyframeIndex, FindsTheKeyframeAtOrBefore)
{
    const auto index = KeyframeIndex::fromFrames({60, 0, 30, 30, 90});
    EXPECT_EQ(index.frames, (std::vector<int64_t>{0, 30, 60, 90}));
    EXPECT_EQ(index.maxGap, 30);
    EXPECT_EQ(index.atOrBefore(0), 0);
    EXPECT_EQ(index.atOrBefore(29), 0);
    EXPECT_EQ(index.atOrBefore(30), 30);
    EXPECT_EQ(index.atOrBefore(500), 90);
    EXPECT_EQ(index.after(30), 60);
    EXPECT_EQ(index.after(90), -1);
    // Nothing at or before: the frame itself.
    EXPECT_EQ(KeyframeIndex::fromFrames({10, 40}).atOrBefore(5), 5);
}

TEST(KeyframeIndex, SeeksAcrossAKeyframeOnlyWhenCheaper)
{
    const auto index = KeyframeIndex::fromFrames({0, 30, 60, 90});
    // 24x keyframe-only playback: frame 30 -> 60 is one decode after a seek,
    // not 30 decodes on.
    EXPECT_TRUE(index.seekBeatsDecodingOn(30, 60));
    // No keyframe in between: decode on.
    EXPECT_FALSE(index.seekBeatsDecodingOn(31, 45));
    // A keyframe just behind the target, far from where we are: seek.
    EXPECT_TRUE(index.seekBeatsDecodingOn(10, 33));
    // Crossing a keyframe right after where we are: decoding on is cheaper.
    EXPECT_FALSE(index.seekBeatsDecodingOn(28, 31));
    // Not a forward jump.
    EXPECT_FALSE(index.seekBeatsDecodingOn(40, 41));
    EXPECT_FALSE(index.seekBeatsDecodingOn(40, 20));
    EXPECT_FALSE(index.seekBeatsDecodingOn(-1, 60));
}

// Marian: scarlet.mp4 (30 fps, keyframe every 30) at 24x in a 60 fps
// sequence = 12 source frames per displayed frame.  Keyframe-only playback
// shows every keyframe once and fetches nothing else.
TEST(KeyframeIndex, KeyframeOnlyPlanNamesTheKeyframesPlaybackShows)
{
    std::vector<int64_t> frames;
    for (int64_t k = 0; k <= 3000; k += 30) frames.push_back(k);
    const auto index =
        std::make_shared<const KeyframeIndex>(KeyframeIndex::fromFrames(frames));

    for (const double step : {12.0, 10.0, 4.0, 45.0, 97.5}) {
        SCOPED_TRACE(step);
        const double anchorPos = 293.0;     // displayed frame on screen now
        // What playback shows: the keyframe of each displayed position.
        std::vector<int64_t> expected;
        constexpr int kShown = 40;
        const int64_t onScreen = index->atOrBefore(std::llround(anchorPos));
        for (int j = 1; j <= kShown; ++j) {
            const int64_t k = index->atOrBefore(
                std::llround(anchorPos + j * step));
            if (k > onScreen && (expected.empty() || k > expected.back()))
                expected.push_back(k);
        }

        DecodeAheadRate rate;
        rate.step = step;
        rate.anchorFrame = std::llround(anchorPos);
        rate.anchorPos = anchorPos;
        rate.keyframesOnly = index;
        // Top-up asks from the frame after the keyframe on screen.
        auto plan = plannedDecodeAheadFrames(rate, onScreen + 1, kShown);
        // The plan may look a little further than kShown positions from
        // fromFrame; compare the overlap.
        plan.resize(std::min(plan.size(), expected.size()));
        expected.resize(plan.size());
        EXPECT_FALSE(plan.empty());
        EXPECT_EQ(plan, expected);
        if (step > 60.0) {   // over two GOPs per frame: keyframes skipped
            bool skipped = false;
            for (size_t i = 1; i < plan.size(); ++i)
                skipped |= plan[i] - plan[i - 1] > 30;
            EXPECT_TRUE(skipped);
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
//  VideoDecoder tests (require FFmpeg + actual file)
// ═════════════════════════════════════════════════════════════════════════════

#ifdef ROUNDTABLE_HAS_FFMPEG

TEST(VideoDecoder, DefaultConstruction)
{
    VideoDecoder decoder;
    EXPECT_FALSE(decoder.isOpen());
}

TEST(VideoDecoder, OpenNonexistent)
{
    VideoDecoder decoder;
    EXPECT_FALSE(decoder.open("nonexistent_test_file.mp4"));
    EXPECT_FALSE(decoder.isOpen());
}

TEST(VideoDecoder, OpenPngDoesNotRetainSourceHandle)
{
    // Locate a real repository PNG, then work on a disposable copy. CTest
    // normally runs under build/, so walk upward rather than assuming cwd.
    std::filesystem::path root = std::filesystem::current_path();
    std::filesystem::path source;
    for (int depth = 0; depth < 8; ++depth) {
        const auto candidate = root / "assets" / "NikkeBKG" / "Ark.png";
        if (std::filesystem::exists(candidate)) {
            source = candidate;
            break;
        }
        if (!root.has_parent_path() || root.parent_path() == root) break;
        root = root.parent_path();
    }
    if (source.empty())
        GTEST_SKIP() << "Repository PNG fixture not found";

    const auto tempPath = std::filesystem::temp_directory_path()
                        / "roundtable_decoder_overwrite_test.png";
    std::error_code ec;
    std::filesystem::remove(tempPath, ec);
    ec.clear();
    ASSERT_TRUE(std::filesystem::copy_file(
        source, tempPath, std::filesystem::copy_options::overwrite_existing, ec))
        << ec.message();

    struct TempGuard {
        std::filesystem::path path;
        ~TempGuard() {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    } guard{tempPath};

    VideoDecoder decoder;
    ASSERT_TRUE(decoder.open(tempPath, /*forceSoftware=*/true));

#ifdef _WIN32
    // Models an editor/Explorer replacement that asks for exclusive access.
    // Any retained decoder read HANDLE makes this fail with error 32.
    HANDLE exclusive = ::CreateFileW(
        tempPath.wstring().c_str(), GENERIC_WRITE | DELETE,
        /*dwShareMode=*/0, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(exclusive, INVALID_HANDLE_VALUE)
        << "PNG remained locked; GetLastError=" << ::GetLastError();
    ::CloseHandle(exclusive);
#endif

    // The decoder owns an immutable memory snapshot and remains usable after
    // the pathname is replaced or removed.
    ASSERT_TRUE(std::filesystem::remove(tempPath, ec)) << ec.message();
    DecodedFrame frame;
    EXPECT_TRUE(decoder.decodeNext(frame));
    EXPECT_GT(frame.width, 0u);
    EXPECT_GT(frame.height, 0u);
}

// Integration test — requires a real video file.
// Set ROUNDTABLE_TEST_VIDEO env var to a .mp4 path to enable.
class VideoDecoderFileTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        const char* env = std::getenv("ROUNDTABLE_TEST_VIDEO");
        if (!env || !std::filesystem::exists(env)) {
            GTEST_SKIP() << "Set ROUNDTABLE_TEST_VIDEO to a .mp4 path to run this test";
        }
        videoPath = env;
    }
    std::string videoPath;
};

// The index read at open must name real keyframes: seeking to one and
// decoding gives a keyframe picture at that frame.
TEST_F(VideoDecoderFileTest, KeyframeIndexNamesRealKeyframes)
{
    VideoDecoder decoder;
    ASSERT_TRUE(decoder.open(videoPath));
    const auto info = decoder.info();
    if (!info.keyframes)
        GTEST_SKIP() << "no keyframe index (intra-only, VFR or unindexed)";
    ASSERT_TRUE(info.keyframes->usable());
    const auto& kf = info.keyframes->frames;
    for (const size_t i : {size_t{1}, kf.size() / 2, kf.size() - 1}) {
        const int64_t k = kf[i];
        SCOPED_TRACE(k);
        ASSERT_TRUE(decoder.seek(static_cast<double>(k) / info.fps,
                                 SeekMode::Precise));
        DecodedFrame frame;
        ASSERT_TRUE(decoder.decodeNext(frame));
        EXPECT_TRUE(frame.isKeyframe);
        EXPECT_EQ(std::llround(frame.timestamp * info.fps), k);
    }
}

// A forward jump past a keyframe without a decoder flush must give the same
// picture as a fresh precise seek (the luma plane, byte for byte), on the
// GPU decoder and in software.
TEST_F(VideoDecoderFileTest, ForwardToKeyframeSeekMatchesAFreshSeek)
{
    const auto lumaOf = [](VideoDecoder& d, const DecodedFrame& f) {
        DecodedFrame cpu;
        const DecodedFrame* src = &f;
        if (f.isHardware) {
            EXPECT_TRUE(d.transferHardwareFrame(f, cpu));
            src = &cpu;
        }
        std::vector<uint8_t> y;
        for (uint32_t row = 0; row < src->height; ++row)
            y.insert(y.end(), src->data[0] + row * src->linesize[0],
                     src->data[0] + row * src->linesize[0] + src->width);
        return y;
    };
    for (const bool sw : {false, true}) {
        SCOPED_TRACE(sw ? "software" : "hardware");
        VideoDecoder walker, fresh;
        ASSERT_TRUE(walker.open(videoPath, sw));
        ASSERT_TRUE(fresh.open(videoPath, sw));
        const auto info = walker.info();
        if (!info.keyframes || info.keyframes->frames.size() < 4)
            GTEST_SKIP() << "needs a long-GOP file with a keyframe index";
        const auto& kf = info.keyframes->frames;
        // Decode a few pictures mid-GOP, then jump to later keyframes and
        // to a frame just past one.
        ASSERT_TRUE(walker.seek((kf[1] + 3) / info.fps, SeekMode::Precise));
        DecodedFrame f;
        for (int i = 0; i < 4; ++i) ASSERT_TRUE(walker.decodeNext(f));
        for (const int64_t target : {kf[2], kf[3] + 2}) {
            SCOPED_TRACE(target);
            ASSERT_TRUE(walker.seek(target / info.fps,
                                    SeekMode::ForwardToKeyframe));
            DecodedFrame a;
            ASSERT_TRUE(walker.decodeNext(a));
            EXPECT_EQ(std::llround(a.timestamp * info.fps), target);
            ASSERT_TRUE(fresh.seek(target / info.fps, SeekMode::Precise));
            DecodedFrame b;
            ASSERT_TRUE(fresh.decodeNext(b));
            EXPECT_EQ(lumaOf(walker, a), lumaOf(fresh, b));
            // Decoding on from there stays correct too.
            ASSERT_TRUE(walker.decodeNext(a));
            ASSERT_TRUE(fresh.decodeNext(b));
            EXPECT_EQ(lumaOf(walker, a), lumaOf(fresh, b));
        }
    }
}

TEST_F(VideoDecoderFileTest, OpenAndQueryInfo)
{
    VideoDecoder decoder;
    ASSERT_TRUE(decoder.open(videoPath));
    EXPECT_TRUE(decoder.isOpen());

    auto info = decoder.info();
    EXPECT_GT(info.width, 0u);
    EXPECT_GT(info.height, 0u);
    EXPECT_GT(info.fps, 0.0);
    // Still-image demuxers legitimately report zero duration.
    EXPECT_GE(info.duration, 0.0);
}

TEST_F(VideoDecoderFileTest, DecodeFirstFrame)
{
    VideoDecoder decoder;
    ASSERT_TRUE(decoder.open(videoPath));

    DecodedFrame frame;
    ASSERT_TRUE(decoder.decodeNext(frame));
    EXPECT_GT(frame.width, 0u);
    EXPECT_GT(frame.height, 0u);
    EXPECT_NE(frame.data[0], nullptr);
}

// A paused Program Monitor can consume a Full-tier frame already produced by
// ordinary preview caching. Keep that non-export route covered so native still
// dimensions survive the complete decode/cache path.
TEST_F(VideoDecoderFileTest, MediaPoolFullTierPreservesStillDimensions)
{
    VideoDecoder probe;
    ASSERT_TRUE(probe.open(videoPath, /*forceSoftware=*/true));
    const VideoStreamInfo expected = probe.info();
    probe.close();

    if (expected.duration > 0.0 && expected.frameCount > 1)
        GTEST_SKIP() << "Test requires a single-frame media source";

    auto cache = std::make_shared<FrameCache>(128ULL * 1024 * 1024);
    MediaPool pool(cache);
    const MediaHandle handle = pool.open(videoPath);
    ASSERT_NE(handle, InvalidMedia);

    auto frame = pool.getFrame(handle, 0, ResolutionTier::Full,
                               /*scrubMode=*/true,
                               /*forceExact=*/false);
    ASSERT_NE(frame, nullptr);
    EXPECT_EQ(frame->tier, ResolutionTier::Full);
    EXPECT_EQ(frame->frameNumber, 0);
    EXPECT_EQ(frame->width, expected.width);
    EXPECT_EQ(frame->height, expected.height);
    EXPECT_EQ(frame->stride, expected.width * 4u);
    EXPECT_GE(frame->pixels.size(),
              static_cast<size_t>(expected.width) * expected.height * 4u);

    // The blocking request already produced frame 0; it must not also queue
    // a prefetch worker to decode the same PNG concurrently.
    EXPECT_EQ(pool.m_perf.prefetchScheduled.load(std::memory_order_relaxed), 0u);
    EXPECT_TRUE(pool.isFrameCached(handle, 0, ResolutionTier::Full));

    auto cached = pool.tryGetExactFrame(handle, 0, ResolutionTier::Full);
    ASSERT_NE(cached, nullptr);
    EXPECT_EQ(cached.get(), frame.get());
}

TEST_F(VideoDecoderFileTest, SeekAndDecode)
{
    VideoDecoder decoder;
    ASSERT_TRUE(decoder.open(videoPath));

    // Seek to 1 second
    ASSERT_TRUE(decoder.seek(1.0, SeekMode::Keyframe));

    DecodedFrame frame;
    ASSERT_TRUE(decoder.decodeNext(frame));
    EXPECT_GT(frame.width, 0u);
}

TEST_F(VideoDecoderFileTest, DecodeMultipleFrames)
{
    VideoDecoder decoder;
    ASSERT_TRUE(decoder.open(videoPath));

    int decoded = 0;
    for (int i = 0; i < 30; ++i) {
        DecodedFrame frame;
        if (decoder.decodeNext(frame)) {
            ++decoded;
        } else {
            break;
        }
    }
    EXPECT_GT(decoded, 0);
}

#endif // ROUNDTABLE_HAS_FFMPEG

// ═════════════════════════════════════════════════════════════════════════════
//  DiskFrameCache tests
// ═════════════════════════════════════════════════════════════════════════════

#include <cache/DiskFrameCache.h>
#include <fstream>
#include <thread>

class DiskFrameCacheTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        // Use a temp directory per test process: ctest runs each test as its
        // own process, and a shared folder lets parallel runs wipe each other.
#ifdef _WIN32
        const auto pid = static_cast<unsigned long>(::GetCurrentProcessId());
#else
        const auto pid = static_cast<unsigned long>(::getpid());
#endif
        m_cacheDir = std::filesystem::temp_directory_path() /
                     ("rt_disk_cache_test_" + std::to_string(pid));
        std::error_code ec;
        std::filesystem::remove_all(m_cacheDir, ec);
        std::filesystem::create_directories(m_cacheDir, ec);
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_cacheDir, ec);
    }

    std::filesystem::path m_cacheDir;
};

TEST_F(DiskFrameCacheTest, PutAndGet)
{
    // Create a small test video file to use as the media source key
    auto testFile = m_cacheDir / "test_media.bin";
    {
        std::ofstream f(testFile, std::ios::binary);
        f << "fake video data for hashing";
    }

    DiskFrameCache cache(m_cacheDir / "cache", 1ULL * 1024 * 1024 * 1024);
    cache.registerMedia(42, testFile);

    auto frame = makeFrame(42, 10);
    frame->unpackedAlpha = true;
    frame->premultipliedAlpha = true;

    // Write synchronously by calling putAsync and waiting
    cache.putAsync(frame);

    // Give the writer thread time to flush
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Should be found on disk now
    EXPECT_TRUE(cache.contains(42, 10, ResolutionTier::Full));

    auto loaded = cache.get(42, 10);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->mediaId, 42u);
    EXPECT_EQ(loaded->frameNumber, 10);
    EXPECT_EQ(loaded->width, 64u);
    EXPECT_EQ(loaded->height, 64u);
    EXPECT_EQ(loaded->stride, 64u * 4);
    EXPECT_TRUE(loaded->unpackedAlpha);
    EXPECT_TRUE(loaded->premultipliedAlpha);
    EXPECT_EQ(loaded->pixels.size(), frame->pixels.size());
    EXPECT_EQ(loaded->pixels[0], 0xAA);
}

TEST_F(DiskFrameCacheTest, MissReturnsNull)
{
    auto testFile = m_cacheDir / "test_media.bin";
    {
        std::ofstream f(testFile, std::ios::binary);
        f << "fake video data";
    }

    DiskFrameCache cache(m_cacheDir / "cache", 1ULL * 1024 * 1024 * 1024);
    cache.registerMedia(1, testFile);

    EXPECT_FALSE(cache.contains(1, 0, ResolutionTier::Full));
    EXPECT_EQ(cache.get(1, 0), nullptr);
}

TEST_F(DiskFrameCacheTest, UnregisteredMediaReturnsNull)
{
    DiskFrameCache cache(m_cacheDir / "cache", 1ULL * 1024 * 1024 * 1024);

    // No media registered — should return null
    EXPECT_EQ(cache.get(99, 0), nullptr);
    EXPECT_FALSE(cache.contains(99, 0, ResolutionTier::Full));
}

TEST_F(DiskFrameCacheTest, ResolutionTiers)
{
    auto testFile = m_cacheDir / "test_media.bin";
    {
        std::ofstream f(testFile, std::ios::binary);
        f << "fake video for tier test";
    }

    DiskFrameCache cache(m_cacheDir / "cache", 1ULL * 1024 * 1024 * 1024);
    cache.registerMedia(1, testFile);

    auto full = makeFrame(1, 0, 1920, 1080);
    full->tier = ResolutionTier::Full;

    auto half = makeFrame(1, 0, 960, 540);
    half->tier = ResolutionTier::Half;

    cache.putAsync(full);
    cache.putAsync(half);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    EXPECT_TRUE(cache.contains(1, 0, ResolutionTier::Full));
    EXPECT_TRUE(cache.contains(1, 0, ResolutionTier::Half));
    EXPECT_FALSE(cache.contains(1, 0, ResolutionTier::Quarter));

    auto loadedFull = cache.get(1, 0, ResolutionTier::Full);
    auto loadedHalf = cache.get(1, 0, ResolutionTier::Half);
    ASSERT_NE(loadedFull, nullptr);
    ASSERT_NE(loadedHalf, nullptr);
    EXPECT_EQ(loadedFull->width, 1920u);
    EXPECT_EQ(loadedHalf->width, 960u);
}

TEST_F(DiskFrameCacheTest, PersistAcrossInstances)
{
    auto testFile = m_cacheDir / "test_media.bin";
    {
        std::ofstream f(testFile, std::ios::binary);
        f << "persistence test data";
    }

    auto cachePath = m_cacheDir / "cache";

    // Instance 1: write frames
    {
        DiskFrameCache cache1(cachePath, 1ULL * 1024 * 1024 * 1024);
        cache1.registerMedia(10, testFile);
        cache1.putAsync(makeFrame(10, 0));
        cache1.putAsync(makeFrame(10, 1));
        cache1.putAsync(makeFrame(10, 2));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        EXPECT_EQ(cache1.entryCount(), 3u);
    }

    // Instance 2: should find frames from disk scan
    {
        DiskFrameCache cache2(cachePath, 1ULL * 1024 * 1024 * 1024);
        cache2.registerMedia(10, testFile);
        EXPECT_EQ(cache2.entryCount(), 3u);
        EXPECT_TRUE(cache2.contains(10, 0, ResolutionTier::Full));
        EXPECT_TRUE(cache2.contains(10, 1, ResolutionTier::Full));
        EXPECT_TRUE(cache2.contains(10, 2, ResolutionTier::Full));

        auto loaded = cache2.get(10, 1);
        ASSERT_NE(loaded, nullptr);
        EXPECT_EQ(loaded->frameNumber, 1);
        EXPECT_EQ(loaded->pixels.size(), 64u * 64 * 4);
    }
}

TEST_F(DiskFrameCacheTest, EvictMedia)
{
    auto testFile = m_cacheDir / "test_media.bin";
    {
        std::ofstream f(testFile, std::ios::binary);
        f << "evict test";
    }

    DiskFrameCache cache(m_cacheDir / "cache", 1ULL * 1024 * 1024 * 1024);
    cache.registerMedia(1, testFile);

    cache.putAsync(makeFrame(1, 0));
    cache.putAsync(makeFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(cache.entryCount(), 2u);

    cache.evictMedia(1);
    EXPECT_EQ(cache.entryCount(), 0u);
    EXPECT_FALSE(cache.contains(1, 0, ResolutionTier::Full));
    EXPECT_FALSE(cache.contains(1, 1, ResolutionTier::Full));
}
