/*
 * test_decoder_pictures.cpp — how VideoDecoder's pictures arrive.
 *
 * Decoding a picture ahead on another thread, and decoding into memory the
 * owner provides (PictureMemory), may change when a picture is ready and where
 * it lies, never what is in it.
 */
#include <gtest/gtest.h>

#include "decode/PictureMemory.h"
#include "decode/PlanarFormat.h"
#include "decode/VideoDecoder.h"

#ifdef ROUNDTABLE_HAS_FFMPEG

#include "../gpu/IndexedVideoFixture.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <new>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

extern "C" {
#include <libavutil/imgutils.h>
}

using namespace rt;
using namespace rt_test;

namespace {

/// The visible part of every plane, one after the other.
std::vector<uint8_t> pixelsOf(const DecodedFrame& frame)
{
    const auto format = static_cast<AVPixelFormat>(frame.rawFormat);
    const int w = static_cast<int>(frame.width), h = static_cast<int>(frame.height);
    std::vector<uint8_t> bytes(static_cast<size_t>(av_image_get_buffer_size(format, w, h, 1)));
    av_image_copy_to_buffer(bytes.data(), static_cast<int>(bytes.size()),
                            frame.data, frame.linesize, format, w, h, 1);
    return bytes;
}

/// The frame number its stripes show.
int indexOf(const DecodedFrame& frame)
{
    const auto planar = planarYuv(frame.rawFormat);
    const int shift = planar ? planar->bitDepth - 8 : 0;
    const uint8_t* row = frame.data[0] + static_cast<ptrdiff_t>(kH / 2) * frame.linesize[0];
    const int stripe = kW / kBits;
    int index = 0;
    for (int bit = 0; bit < kBits; ++bit) {
        const int x = bit * stripe + stripe / 2;
        const int value = shift > 0
            ? reinterpret_cast<const uint16_t*>(row)[x] >> shift : row[x];
        if (value > 128) index |= 1 << bit;
    }
    return index;
}

/// Ordinary memory that notices writes past the end of a block.
class TestMemory final : public PictureMemory
{
public:
    std::shared_ptr<uint8_t> take(size_t bytes) noexcept override
    {
        if (refuse) return nullptr;
        auto* data = static_cast<uint8_t*>(::operator new(bytes + kGuard, kAlign, std::nothrow));
        if (!data) return nullptr;
        std::memset(data, 0x5A, bytes);   // a picture must not rely on zeros
        std::memset(data + bytes, 0xA5, kGuard);
        ++taken;
        ++lent;
        return {data, [this, bytes](uint8_t* p) {
                    for (size_t i = 0; i < kGuard; ++i)
                        if (p[bytes + i] != 0xA5) overrun = true;
                    ::operator delete(p, kAlign);
                    --lent;
                }};
    }

    std::atomic<bool> refuse{false};
    std::atomic<bool> overrun{false};
    std::atomic<int>  taken{0};
    std::atomic<int>  lent{0};

private:
    static constexpr size_t           kGuard = 256;
    static constexpr std::align_val_t kAlign{64};
};

struct Video
{
    const char*   name;
    AVPixelFormat proRes;
    int           width{kW};
    int           height{kH};
};

/// Every test runs with slice threads and with frame threads.
class DecoderPicturesTest : public ::testing::TestWithParam<std::tuple<Video, bool>>
{
protected:
    static constexpr int kCount = 24;

    void SetUp() override
    {
        std::string name = ::testing::UnitTest::GetInstance()->current_test_info()->name();
        std::replace(name.begin(), name.end(), '/', '_');
        m_path = std::filesystem::temp_directory_path() / ("rt_decoder_pictures_" + name + ".mp4");
        const Video& video = std::get<0>(GetParam());
        if (!writeIndexedVideo(m_path.string(), {.proRes = video.proRes, .width = video.width,
                                                 .height = video.height, .frames = kCount}))
            GTEST_SKIP() << "no encoder for this in this FFmpeg";
    }
    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
    }

    bool open(VideoDecoder& decoder) const
    {
        return decoder.open(m_path, /*forceSoftware=*/true, /*maxThreads=*/4,
                            /*sliceOnlyThreading=*/std::get<1>(GetParam()));
    }
    /// The whole file, decoded the plain way.
    std::vector<std::vector<uint8_t>> plainPictures() const
    {
        std::vector<std::vector<uint8_t>> pictures;
        VideoDecoder decoder;
        DecodedFrame frame;
        if (open(decoder))
            while (decoder.decodeNext(frame)) pictures.push_back(pixelsOf(frame));
        return pictures;
    }

    std::filesystem::path m_path;
};

std::string videoName(const ::testing::TestParamInfo<std::tuple<Video, bool>>& info)
{
    return std::string(std::get<0>(info.param).name) +
           (std::get<1>(info.param) ? "SliceThreads" : "FrameThreads");
}

INSTANTIATE_TEST_SUITE_P(Videos, DecoderPicturesTest,
    ::testing::Combine(::testing::Values(Video{"Mpeg4", AV_PIX_FMT_NONE},
                                         Video{"ProRes422", AV_PIX_FMT_YUV422P10},
                                         Video{"ProRes4444", AV_PIX_FMT_YUVA444P10},
                                         // The decoder pads these to whole blocks.
                                         Video{"ProRes422Odd", AV_PIX_FMT_YUV422P10, 270, 130},
                                         Video{"ProRes4444Odd", AV_PIX_FMT_YUVA444P10, 270, 130}),
                       ::testing::Bool()),
    videoName);

} // namespace

// ── Decode-ahead ────────────────────────────────────────────────────────────

TEST_P(DecoderPicturesTest, DecodingAheadGivesTheSamePictures)
{
    const auto expected = plainPictures();
    ASSERT_EQ(expected.size(), static_cast<size_t>(kCount));

    VideoDecoder decoder;
    ASSERT_TRUE(open(decoder));
    DecodedFrame frame;
    for (int i = 0; i < kCount; ++i) {
        ASSERT_TRUE(decoder.decodeNext(frame)) << "frame " << i;
        EXPECT_EQ(frame.frameIndex, i);
        decoder.startDecodeAhead();
        decoder.startDecodeAhead();   // one is under way already
        if (i < 5) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        // The picture handed out stays while the next one is decoded.
        EXPECT_EQ(pixelsOf(frame), expected[static_cast<size_t>(i)]) << "frame " << i;
    }
    EXPECT_FALSE(decoder.decodeNext(frame));
    decoder.startDecodeAhead();   // nothing left to decode
    EXPECT_FALSE(decoder.decodeNext(frame));

    ASSERT_TRUE(decoder.seekToFrame(0));
    ASSERT_TRUE(decoder.decodeNext(frame));
    EXPECT_EQ(indexOf(frame), 0);
}

TEST_P(DecoderPicturesTest, MovingAwayFromAPictureDecodedAhead)
{
    VideoDecoder decoder;
    ASSERT_TRUE(open(decoder));
    DecodedFrame frame;
    const auto expectNext = [&](int index) {
        ASSERT_TRUE(decoder.decodeNext(frame)) << "frame " << index;
        EXPECT_EQ(indexOf(frame), index);
    };
    expectNext(0);
    decoder.startDecodeAhead();
    ASSERT_TRUE(decoder.seekToFrame(17));
    expectNext(17);
    decoder.startDecodeAhead();
    ASSERT_TRUE(decoder.seekToFrame(3));
    expectNext(3);
    decoder.startDecodeAhead();
    ASSERT_TRUE(decoder.advanceTo(decoder.frameToSeconds(4)));   // the one decoded ahead
    expectNext(4);
    decoder.startDecodeAhead();
    ASSERT_TRUE(decoder.advanceTo(decoder.frameToSeconds(9)));   // beyond it
    expectNext(9);
}

TEST_P(DecoderPicturesTest, ClosingWhileDecodingAhead)
{
    DecodedFrame frame;
    for (int round = 0; round < 3; ++round) {
        VideoDecoder decoder;
        ASSERT_TRUE(open(decoder));
        ASSERT_TRUE(decoder.decodeNext(frame));
        decoder.startDecodeAhead();
        if (round > 0) decoder.close();
        if (round > 1) {
            ASSERT_TRUE(open(decoder));
            ASSERT_TRUE(decoder.decodeNext(frame));
            EXPECT_EQ(indexOf(frame), 0);
        }
    }
}

// ── The owner's picture memory ──────────────────────────────────────────────

TEST_P(DecoderPicturesTest, PicturesInTheOwnersMemoryAreTheSame)
{
    const auto expected = plainPictures();
    ASSERT_EQ(expected.size(), static_cast<size_t>(kCount));
    const bool used = std::get<0>(GetParam()).proRes != AV_PIX_FMT_NONE;   // 8-bit is not

    const auto memory = std::make_shared<TestMemory>();
    {
        VideoDecoder decoder;
        decoder.setPictureMemory(memory);
        ASSERT_TRUE(open(decoder));
        DecodedFrame frame;
        for (int i = 0; i < kCount; ++i) {
            ASSERT_TRUE(decoder.decodeNext(frame)) << "frame " << i;
            EXPECT_EQ(pixelsOf(frame), expected[static_cast<size_t>(i)]) << "frame " << i;
            decoder.startDecodeAhead();
        }
        EXPECT_EQ(memory->taken, used ? kCount : 0);
        if (used) {
            EXPECT_GT(memory->lent, 0);
        }

        // No room any more: the decoder falls back on its own memory.
        memory->refuse = true;
        ASSERT_TRUE(decoder.seekToFrame(0));
        for (int i = 0; i < kCount; ++i) {
            ASSERT_TRUE(decoder.decodeNext(frame)) << "frame " << i;
            EXPECT_EQ(pixelsOf(frame), expected[static_cast<size_t>(i)]) << "frame " << i;
        }
        EXPECT_EQ(memory->taken, used ? kCount : 0);
    }
    EXPECT_EQ(memory->lent, 0) << "a closed decoder kept a picture";
    EXPECT_FALSE(memory->overrun);
}

TEST(PlanarYuv, KnowsItsFormats)
{
    const auto expectFormat = [](AVPixelFormat format, int bits, int shiftW, int shiftH,
                                 bool alpha) {
        const auto planar = planarYuv(format);
        ASSERT_TRUE(planar) << av_get_pix_fmt_name(format);
        EXPECT_EQ(planar->bitDepth, bits) << av_get_pix_fmt_name(format);
        EXPECT_EQ(planar->chromaShiftW, shiftW) << av_get_pix_fmt_name(format);
        EXPECT_EQ(planar->chromaShiftH, shiftH) << av_get_pix_fmt_name(format);
        EXPECT_EQ(planar->hasAlpha, alpha) << av_get_pix_fmt_name(format);
    };
    expectFormat(AV_PIX_FMT_YUV420P, 8, 1, 1, false);
    expectFormat(AV_PIX_FMT_YUVJ422P, 8, 1, 0, false);
    expectFormat(AV_PIX_FMT_YUVA444P, 8, 0, 0, true);
    expectFormat(AV_PIX_FMT_YUV420P10LE, 10, 1, 1, false);
    expectFormat(AV_PIX_FMT_YUV422P10LE, 10, 1, 0, false);
    expectFormat(AV_PIX_FMT_YUV444P12LE, 12, 0, 0, false);
    expectFormat(AV_PIX_FMT_YUVA444P12LE, 12, 0, 0, true);
    for (const AVPixelFormat format :
         {AV_PIX_FMT_NONE, AV_PIX_FMT_NV12, AV_PIX_FMT_P010LE, AV_PIX_FMT_YUV422P10BE,
          AV_PIX_FMT_GBRP, AV_PIX_FMT_GBRP10LE, AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY10LE,
          AV_PIX_FMT_YUYV422, AV_PIX_FMT_BGRA, AV_PIX_FMT_CUDA})
        EXPECT_FALSE(planarYuv(format)) << static_cast<int>(format);
}

#endif // ROUNDTABLE_HAS_FFMPEG
