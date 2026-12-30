/*
 * test_nv12_converter.cpp — Nv12Converter makes the RGB that the colour
 * standards define, and close to what the CPU path makes of the same picture
 * (convertDecodedToBgra), because the frame cache mixes frames from both. It
 * reads pictures in GpuPictureMemory where they lie.
 */
#include <gtest/gtest.h>

#include "GpuContext.h"
#include "Nv12Converter.h"
#include "cache/FrameCache.h"
#include "decode/ConvertDecodedFrame.h"
#include "decode/PlanarFormat.h"
#include "playback/GpuPictureMemory.h"
#include "playback/MediaPoolPrefetchGpu.h"

#ifdef ROUNDTABLE_HAS_FFMPEG

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

using namespace rt;
using Output = Nv12Converter::Output;

namespace {

/// Sample values are 8-bit ones here, scaled up to the format's depth.
using Sample = std::function<double(int component, double u, double v)>;

/// A picture the way FFmpeg's decoders deliver one.
struct SourcePicture
{
    std::shared_ptr<AVFrame> av;
    DecodedFrame             decoded;
    VideoStreamInfo          info;
};

/// `sample` gets each component's position in the picture, 0 to 1.
SourcePicture makePicture(AVPixelFormat format, int w, int h, const Sample& sample)
{
    SourcePicture picture;
    picture.av = {av_frame_alloc(), [](AVFrame* f) { av_frame_free(&f); }};
    AVFrame& frame = *picture.av;
    frame.format = format;
    frame.width  = w;
    frame.height = h;
    if (av_frame_get_buffer(&frame, 64) < 0) return {};
    // Whatever reads the padding shows.
    for (const AVBufferRef* buffer : frame.buf)
        if (buffer) std::memset(buffer->data, 0xEE, buffer->size);

    const AVPixFmtDescriptor& desc = *av_pix_fmt_desc_get(format);
    for (int c = 0; c < desc.nb_components; ++c) {
        const AVComponentDescriptor& comp = desc.comp[c];
        const bool chroma = c == 1 || c == 2;
        const int cw = chroma ? AV_CEIL_RSHIFT(w, desc.log2_chroma_w) : w;
        const int ch = chroma ? AV_CEIL_RSHIFT(h, desc.log2_chroma_h) : h;
        const int top = (1 << comp.depth) - 1;
        for (int y = 0; y < ch; ++y) {
            uint8_t* row = frame.data[comp.plane] +
                           static_cast<ptrdiff_t>(y) * frame.linesize[comp.plane];
            for (int x = 0; x < cw; ++x) {
                const double value = sample(c, (x + 0.5) / cw, (y + 0.5) / ch);
                // Alpha runs to the top of its range, the others by powers of two.
                const double scaled = c == 3 ? value * top / 255.0
                                             : value * (1 << (comp.depth - 8));
                const int code = std::clamp(static_cast<int>(std::lround(scaled)), 0, top);
                uint8_t* const at = row + x * comp.step + comp.offset;
                if (comp.depth > 8) {
                    const auto word = static_cast<uint16_t>(code << comp.shift);
                    std::memcpy(at, &word, sizeof(word));
                } else {
                    *at = static_cast<uint8_t>(code);
                }
            }
        }
    }

    DecodedFrame& decoded = picture.decoded;
    for (int i = 0; i < 4; ++i) {
        decoded.data[i]     = frame.data[i];
        decoded.linesize[i] = frame.linesize[i];
    }
    decoded.width     = static_cast<uint32_t>(w);
    decoded.height    = static_cast<uint32_t>(h);
    decoded.rawFormat = format;
    decoded.avFrame   = &frame;

    picture.info.width         = decoded.width;
    picture.info.height        = decoded.height;
    picture.info.bitDepth      = desc.comp[0].depth;
    picture.info.hasAlpha      = (desc.flags & AV_PIX_FMT_FLAG_ALPHA) != 0;
    picture.info.colorMatrix   = ColorMatrix::BT709;
    picture.info.colorRange    = ColorRange::Limited;
    picture.info.colorTransfer = ColorTransfer::Sdr;
    return picture;
}

/// Colours that change slowly and evenly: what a pixel should be is known at
/// any output size, whatever samples a converter blends for it.
double gentleColours(int component, double u, double v)
{
    switch (component) {
        case 0:  return 60.0 + 130.0 * (u + v) / 2.0;
        case 1:  return 100.0 + 56.0 * v;
        case 2:  return 156.0 - 56.0 * u;
        default: return 40.0 + 200.0 * u;   // alpha; the CPU path blacks out alpha 0
    }
}

Sample plain(double y, double cb, double cr, double a = 255.0)
{
    return [=](int component, double, double) {
        return component == 0 ? y : component == 1 ? cb : component == 2 ? cr : a;
    };
}

std::vector<uint8_t> convertOnCpu(const SourcePicture& picture, int dstW, int dstH)
{
    void* sws = nullptr;
    int srcW = 0, srcH = 0, srcFmt = 0, keyW = 0, keyH = 0;
    CachedFrame out;
    const bool ok = convertDecodedToBgra(
        picture.decoded, resolveDecodedAvFormat(picture.decoded), dstW, dstH, picture.info,
        "plain.mov", {sws, srcW, srcH, srcFmt, keyW, keyH}, nullptr, out);
    sws_freeContext(static_cast<SwsContext*>(sws));
    if (!ok) return {};
    out.pixels.resize(static_cast<size_t>(dstW) * dstH * 4);
    return {out.pixels.begin(), out.pixels.end()};
}

int largestDifference(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    if (a.size() != b.size() || a.empty()) return 256;
    int largest = 0;
    for (size_t i = 0; i < a.size(); ++i) largest = std::max(largest, std::abs(a[i] - b[i]));
    return largest;
}

/// How far `bgra`, made from a picture of gentleColours, is from the colours
/// that the picture's matrix and range define.
double largestError(const std::vector<uint8_t>& bgra, int w, int h, const VideoStreamInfo& info)
{
    if (bgra.size() != static_cast<size_t>(w) * h * 4) return 256.0;
    const ColorConversion color = resolveColorConversion(info);
    const double kr = color.matrix == ColorMatrix::BT601  ? 0.299
                    : color.matrix == ColorMatrix::BT2020 ? 0.2627 : 0.2126;
    const double kb = color.matrix == ColorMatrix::BT601  ? 0.114
                    : color.matrix == ColorMatrix::BT2020 ? 0.0593 : 0.0722;
    const double black = color.fullRange ? 0.0 : 16.0;
    const double lumaSwing = color.fullRange ? 255.0 : 219.0;
    const double chromaSwing = color.fullRange ? 255.0 : 224.0;
    double largest = 0.0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const double u = (x + 0.5) / w, v = (y + 0.5) / h;
            const double luma = (gentleColours(0, u, v) - black) / lumaSwing;
            const double r = luma + 2.0 * (1.0 - kr) * (gentleColours(2, u, v) - 128.0) / chromaSwing;
            const double b = luma + 2.0 * (1.0 - kb) * (gentleColours(1, u, v) - 128.0) / chromaSwing;
            const double g = (luma - kr * r - kb * b) / (1.0 - kr - kb);
            const double alpha = info.hasAlpha ? gentleColours(3, u, v) / 255.0 : 1.0;
            const double expected[4] = {b, g, r, alpha};
            for (int c = 0; c < 4; ++c)
                largest = std::max(largest, std::abs(
                    bgra[(static_cast<size_t>(y) * w + x) * 4 + c] -
                    255.0 * std::clamp(expected[c], 0.0, 1.0)));
        }
    return largest;
}

double fromHalf(uint16_t half)   // zero and up, finite
{
    const int exponent = half >> 10, mantissa = half & 1023;
    return exponent == 0 ? std::ldexp(mantissa, -24) : std::ldexp(1024 + mantissa, exponent - 25);
}

class Nv12ConverterTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite() { s_gpu = GpuContext::get().init(); }
    static void TearDownTestSuite() { if (s_gpu) GpuContext::get().shutdown(); }

    void SetUp() override
    {
        if (!s_gpu) GTEST_SKIP() << "No Vulkan device";
        auto& gpu = GpuContext::get();
        m_converter.init(gpu.device(), gpu.allocator(), gpu.cmdPool(), gpu.computeQueue());
    }
    void TearDown() override { m_converter.shutdown(); }

    std::vector<uint8_t> convert(const Nv12Converter::Picture& picture, int dstW, int dstH,
                                 Output output = Output::Bgra8)
    {
        std::vector<uint8_t> pixels;
        if (!m_converter.convertAndReadback(picture, static_cast<uint32_t>(dstW),
                                            static_cast<uint32_t>(dstH), output, pixels))
            return {};
        return pixels;
    }
    std::vector<uint8_t> convert(const SourcePicture& source, int dstW, int dstH,
                                 Output output = Output::Bgra8)
    {
        Nv12Converter::Picture picture;
        if (!Nv12Converter::describe(source.decoded, resolveColorConversion(source.info), picture))
            return {};
        return convert(picture, dstW, dstH, output);
    }

    static inline bool s_gpu = false;
    Nv12Converter      m_converter;
};

constexpr AVPixelFormat kPlanar16[] = {
    AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_YUV422P10LE, AV_PIX_FMT_YUV422P12LE,
    AV_PIX_FMT_YUV444P10LE, AV_PIX_FMT_YUV444P12LE, AV_PIX_FMT_YUVA444P10LE,
    AV_PIX_FMT_YUVA444P12LE,
};

/// One of each kind that decoders deliver.
constexpr AVPixelFormat kFormats[] = {
    AV_PIX_FMT_NV12, AV_PIX_FMT_P010LE, AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV422P,
    AV_PIX_FMT_YUV444P, AV_PIX_FMT_YUVA420P, AV_PIX_FMT_YUV420P10LE,
    AV_PIX_FMT_YUV422P10LE, AV_PIX_FMT_YUV422P12LE, AV_PIX_FMT_YUV444P10LE,
    AV_PIX_FMT_YUV444P12LE, AV_PIX_FMT_YUVA444P10LE, AV_PIX_FMT_YUVA444P12LE,
};

/// Every kind in every colour space, with its name for messages.
void forEachKind(const std::function<void(AVPixelFormat, ColorMatrix, ColorRange)>& body)
{
    for (const AVPixelFormat format : kFormats)
        for (const ColorMatrix matrix :
             {ColorMatrix::BT709, ColorMatrix::BT601, ColorMatrix::BT2020})
            for (const ColorRange range : {ColorRange::Limited, ColorRange::Full}) {
                SCOPED_TRACE(std::string(av_get_pix_fmt_name(format)) + " matrix " +
                             std::to_string(static_cast<int>(matrix)) + " range " +
                             std::to_string(static_cast<int>(range)));
                body(format, matrix, range);
            }
}

/// Hard edges between strong colours, at odd places.
double patchwork(int component, double u, double v)
{
    const int cell = static_cast<int>(u * 7.0) * 3 + static_cast<int>(v * 5.0) * 5;
    switch (component) {
        case 0:  return 40.0 + (cell * 37) % 180;
        case 1:  return 70.0 + (cell * 53) % 116;
        case 2:  return 70.0 + (cell * 29) % 116;
        default: return 90.0 + (cell * 41) % 160;
    }
}

} // namespace

// Starting CUDA takes a third of a second, so the playback report, which asks
// for its figures while the picture runs, must not be what starts it.
TEST_F(Nv12ConverterTest, AskingForCudaFiguresDoesNotStartCuda)
{
    auto& gpu = GpuContext::get();
    EXPECT_EQ(gpu.cudaVulkanInteropIfRunning(), nullptr);
    EXPECT_EQ(gpu.cudaVulkanInteropIfRunning(), nullptr);
    if (CudaVulkanInterop* const started = gpu.cudaVulkanInterop())
        EXPECT_EQ(gpu.cudaVulkanInteropIfRunning(), started);
}

// ── The right colours ───────────────────────────────────────────────────────

TEST_F(Nv12ConverterTest, EveryKindOfVideoGetsTheRightColours)
{
    forEachKind([&](AVPixelFormat format, ColorMatrix matrix, ColorRange range) {
        auto picture = makePicture(format, 270, 130, gentleColours);
        picture.info.colorMatrix = matrix;
        picture.info.colorRange  = range;
        const double allowed = picture.info.bitDepth > 8 ? 1.5 : 2.5;
        for (const auto [w, h] : {std::pair{270, 130}, std::pair{135, 65}, std::pair{68, 33}})
            EXPECT_LE(largestError(convert(picture, w, h), w, h, picture.info), allowed)
                << w << 'x' << h;
    });
}

// Scrubbing and pausing convert on the CPU, playback and export on the GPU, and
// the frame cache keeps both: the colours must not jump between them.
TEST_F(Nv12ConverterTest, TheCpuMakesTheSamePictures)
{
    forEachKind([&](AVPixelFormat format, ColorMatrix matrix, ColorRange range) {
        for (const auto& [name, sample] :
             {std::pair{"gentle", &gentleColours}, std::pair{"patchwork", &patchwork}}) {
            auto picture = makePicture(format, 280, 136, *sample);
            picture.info.colorMatrix = matrix;
            picture.info.colorRange  = range;
            for (const int divisor : {1, 2, 4}) {
                const int w = 280 / divisor, h = 136 / divisor;
                EXPECT_LE(largestDifference(convert(picture, w, h), convertOnCpu(picture, w, h)), 3)
                    << name << " at 1/" << divisor;
            }
        }
    });
}

TEST_F(Nv12ConverterTest, BrighterThanWhiteKeepsItsColour)
{
    // Cameras record highlights above white. Cut to white before the colour is
    // worked out, this one's red would come out at 169.
    for (const AVPixelFormat format :
         {AV_PIX_FMT_NV12, AV_PIX_FMT_YUV420P, AV_PIX_FMT_P010LE, AV_PIX_FMT_YUV422P10LE}) {
        SCOPED_TRACE(av_get_pix_fmt_name(format));
        const auto picture = makePicture(format, 64, 32, plain(245, 128, 80));
        for (const auto& pixels : {convert(picture, 64, 32), convertOnCpu(picture, 64, 32)}) {
            ASSERT_EQ(pixels.size(), 64u * 32u * 4u);
            EXPECT_EQ(pixels[0], 255);
            EXPECT_EQ(pixels[1], 255);
            EXPECT_NEAR(pixels[2], 180.6, 1.0);
        }
    }
}

TEST_F(Nv12ConverterTest, SmallPicturesAverageAllOfTheDetail)
{
    // Two columns in four are white. A quarter of the size that reads only the
    // middle two would be all white, and flicker when the picture moves.
    const Sample stripes = [](int component, double u, double) {
        const int column = static_cast<int>(u * 256.0) % 4;
        return component == 0 ? (column == 1 || column == 2 ? 235.0 : 16.0) : 128.0;
    };
    for (const AVPixelFormat format : {AV_PIX_FMT_NV12, AV_PIX_FMT_YUV422P10LE}) {
        SCOPED_TRACE(av_get_pix_fmt_name(format));
        const auto picture = makePicture(format, 256, 128, stripes);
        for (const auto& pixels : {convert(picture, 64, 32), convertOnCpu(picture, 64, 32)}) {
            ASSERT_EQ(pixels.size(), 64u * 32u * 4u);
            for (size_t i = 0; i < pixels.size(); i += 4)
                ASSERT_NEAR(pixels[i], 127.5, 2.0) << "pixel " << i / 4;
        }
    }
}

TEST_F(Nv12ConverterTest, WhiteBlackAndAlphaAreExact)
{
    const auto expectPixel = [&](const SourcePicture& picture, std::array<int, 4> bgra) {
        const auto pixels = convert(picture, 16, 16);
        ASSERT_EQ(pixels.size(), 16u * 16u * 4u);
        for (size_t i = 0; i < pixels.size(); ++i)
            ASSERT_EQ(pixels[i], bgra[i % 4]) << "byte " << i;
    };
    for (const AVPixelFormat format : kFormats) {
        SCOPED_TRACE(av_get_pix_fmt_name(format));
        expectPixel(makePicture(format, 16, 16, plain(235, 128, 128)), {255, 255, 255, 255});
        expectPixel(makePicture(format, 16, 16, plain(16, 128, 128)), {0, 0, 0, 255});
        auto full = makePicture(format, 16, 16, plain(255, 128, 128));
        full.info.colorRange = ColorRange::Full;
        expectPixel(full, {255, 255, 255, 255});
        full = makePicture(format, 16, 16, plain(0, 128, 128));
        full.info.colorRange = ColorRange::Full;
        expectPixel(full, {0, 0, 0, 255});
    }
    // Straight alpha. A transparent pixel loses its colour, which would show at
    // the edges in the compositor; an export's half floats go to a file.
    expectPixel(makePicture(AV_PIX_FMT_YUVA444P12LE, 16, 16, plain(235, 128, 128, 77)),
                {255, 255, 255, 77});
    const auto transparent = makePicture(AV_PIX_FMT_YUVA444P12LE, 16, 16, plain(235, 128, 128, 0));
    expectPixel(transparent, {0, 0, 0, 0});
    const auto floats = convert(transparent, 16, 16, Output::Rgba16f);
    ASSERT_EQ(floats.size(), 16u * 16u * 8u);
    uint16_t rgba[4];
    std::memcpy(rgba, floats.data(), sizeof(rgba));
    EXPECT_NEAR(fromHalf(rgba[0]), 1.0, 0.001);
    EXPECT_EQ(rgba[3], 0);
}

TEST_F(Nv12ConverterTest, FloatPicturesAgreeWithEightBitOnes)
{
    for (const AVPixelFormat format : kFormats) {
        SCOPED_TRACE(av_get_pix_fmt_name(format));
        const auto picture = makePicture(format, 96, 48, gentleColours);
        const auto bytes  = convert(picture, 96, 48);
        const auto floats = convert(picture, 96, 48, Output::Rgba16f);
        ASSERT_EQ(bytes.size(), 96u * 48u * 4u);
        ASSERT_EQ(floats.size(), 96u * 48u * 8u);
        for (size_t pixel = 0; pixel < 96u * 48u; ++pixel) {
            uint16_t rgba[4];
            std::memcpy(rgba, floats.data() + pixel * 8, sizeof(rgba));
            for (int c = 0; c < 4; ++c) {
                const int inBgra = c == 3 ? 3 : 2 - c;
                ASSERT_NEAR(fromHalf(rgba[c]) * 255.0, bytes[pixel * 4 + inBgra], 0.75)
                    << "pixel " << pixel << " component " << c;
            }
        }
    }
}

TEST_F(Nv12ConverterTest, TakesPicturesStoredBottomUp)
{
    for (const AVPixelFormat format :
         {AV_PIX_FMT_NV12, AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV422P10LE}) {
        SCOPED_TRACE(av_get_pix_fmt_name(format));
        auto picture = makePicture(format, 128, 64, gentleColours);
        const auto expected = convert(picture, 128, 64);
        ASSERT_FALSE(expected.empty());

        // The same rows in the opposite order, described from the last one up.
        const AVPixFmtDescriptor& desc = *av_pix_fmt_desc_get(format);
        for (int i = 0; i < av_pix_fmt_count_planes(format); ++i) {
            const int rows = i == 0 ? 64 : AV_CEIL_RSHIFT(64, desc.log2_chroma_h);
            const int linesize = picture.decoded.linesize[i];
            uint8_t* const first = picture.decoded.data[i];
            for (int row = 0; row < rows / 2; ++row)
                std::swap_ranges(first + row * linesize, first + (row + 1) * linesize,
                                 first + (rows - 1 - row) * linesize);
            picture.decoded.data[i]     = first + (rows - 1) * linesize;
            picture.decoded.linesize[i] = -linesize;
        }
        EXPECT_EQ(convert(picture, 128, 64), expected);
    }
}

TEST_F(Nv12ConverterTest, LeavesWhatNoShaderHandlesToTheCpu)
{
    Nv12Converter::Picture described;
    const auto handles = [&](const SourcePicture& picture) {
        return Nv12Converter::describe(picture.decoded, resolveColorConversion(picture.info),
                                       described);
    };
    auto planar = makePicture(AV_PIX_FMT_YUV422P10LE, 64, 32, gentleColours);
    EXPECT_TRUE(handles(planar));
    planar.info.colorTransfer = ColorTransfer::PQ;
    EXPECT_TRUE(handles(planar)) << "HDR: no tone mapping here, but none on the CPU either";
    planar.decoded.isHardware = true;
    EXPECT_FALSE(handles(planar)) << "a picture in video memory";
    planar.decoded.isHardware = false;
    planar.decoded.data[2] = nullptr;
    EXPECT_FALSE(handles(planar)) << "a missing plane";

    for (const AVPixelFormat format : kFormats) {
        EXPECT_TRUE(Nv12Converter::handles(format)) << av_get_pix_fmt_name(format);
        EXPECT_TRUE(handles(makePicture(format, 64, 32, gentleColours)))
            << av_get_pix_fmt_name(format);
    }
    for (const AVPixelFormat format :
         {AV_PIX_FMT_GBRP10LE, AV_PIX_FMT_BGRA, AV_PIX_FMT_YUYV422, AV_PIX_FMT_GRAY8}) {
        auto other = makePicture(AV_PIX_FMT_YUV444P10LE, 64, 32, gentleColours);
        other.decoded.rawFormat = format;
        EXPECT_FALSE(handles(other)) << av_get_pix_fmt_name(format);
        EXPECT_FALSE(Nv12Converter::handles(format)) << av_get_pix_fmt_name(format);
    }
}

// ── A prefetch worker's converters ──────────────────────────────────────────

TEST_F(Nv12ConverterTest, AWorkerKeepsAConverterForEachSize)
{
    WorkerGpuState worker;
    ASSERT_TRUE(initWorkerGpuState(worker, "converter test"));
    const auto first = worker.ensureNv12Converter(64, 36, 32, 18);
    ASSERT_TRUE(first);
    EXPECT_NE(worker.ensureNv12Converter(96, 54, 32, 18), first);
    EXPECT_NE(worker.ensureNv12Converter(64, 36, 64, 36), first);
    EXPECT_EQ(worker.ensureNv12Converter(64, 36, 32, 18), first);
}

// ── Pictures in GpuPictureMemory ────────────────────────────────────────────

TEST_F(Nv12ConverterTest, ReadsPicturesWhereTheyLie)
{
    for (const AVPixelFormat format : kPlanar16) {
        SCOPED_TRACE(av_get_pix_fmt_name(format));
        const auto source = makePicture(format, 270, 130, gentleColours);
        Nv12Converter::Picture picture;
        ASSERT_TRUE(Nv12Converter::describe(source.decoded, resolveColorConversion(source.info),
                                            picture));
        const auto expected = convert(picture, 270, 130);
        ASSERT_FALSE(expected.empty());

        // Move the planes into one block, each with rows of its own length.
        const AVPixFmtDescriptor& desc = *av_pix_fmt_desc_get(format);
        const auto memory = std::make_shared<GpuPictureMemory>(64u << 20);
        const auto block  = memory->take(8u << 20);
        ASSERT_TRUE(block);
        size_t offset = 0;
        for (int i = 0; i < desc.nb_components; ++i) {
            const bool chroma = i == 1 || i == 2;
            const int rows     = AV_CEIL_RSHIFT(130, chroma ? desc.log2_chroma_h : 0);
            const int rowBytes = AV_CEIL_RSHIFT(270, chroma ? desc.log2_chroma_w : 0) * 2;
            const int linesize = rowBytes + 64 + 32 * i;
            uint8_t* const at = block.get() + offset;
            av_image_copy_plane(at, linesize, source.decoded.data[i], source.decoded.linesize[i],
                                rowBytes, rows);
            const auto where = memory->find(at);
            ASSERT_NE(where.buffer, VK_NULL_HANDLE);
            EXPECT_EQ(where.offset, offset);
            // No CPU pointer, so nothing but the buffer can supply the plane.
            picture.planes[static_cast<size_t>(i)] = {nullptr, linesize, where.buffer, where.offset};
            offset += static_cast<size_t>(linesize) * rows + 256;
            offset -= offset % 256;
        }
        EXPECT_EQ(convert(picture, 270, 130), expected);
    }
}

TEST_F(Nv12ConverterTest, PictureMemoryIsReusedAndStaysWithinItsBudget)
{
    constexpr size_t kBlock = 1u << 20;
    const auto memory = std::make_shared<GpuPictureMemory>(2 * kBlock);
    auto first = memory->take(kBlock);
    ASSERT_TRUE(first);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(first.get()) % 64, 0u);
    std::memset(first.get(), 1, kBlock);
    const uint8_t* const address = first.get();
    first.reset();
    EXPECT_EQ(memory->size(), kBlock) << "kept for the next picture";
    first = memory->take(kBlock);
    EXPECT_EQ(first.get(), address);

    auto second = memory->take(kBlock);
    ASSERT_TRUE(second);
    EXPECT_FALSE(memory->take(kBlock)) << "over budget";
    EXPECT_EQ(memory->size(), 2 * kBlock);

    // An idle block of another size makes room.
    second.reset();
    second = memory->take(kBlock / 2);
    ASSERT_TRUE(second);
    EXPECT_EQ(memory->size(), kBlock + kBlock / 2);

    EXPECT_EQ(memory->find(first.get()).offset, 0u);
    EXPECT_EQ(memory->find(first.get() + kBlock - 1).offset, kBlock - 1);
    EXPECT_NE(memory->find(first.get()).buffer, memory->find(second.get()).buffer);
    const uint8_t elsewhere = 0;
    EXPECT_EQ(memory->find(&elsewhere).buffer, VK_NULL_HANDLE);
    EXPECT_EQ(memory->find(nullptr).buffer, VK_NULL_HANDLE);

    second.reset();
    memory->releaseIdle(std::chrono::hours(1));
    EXPECT_EQ(memory->size(), kBlock + kBlock / 2) << "used just now";
    memory->releaseIdle(std::chrono::seconds(0));
    EXPECT_EQ(memory->size(), kBlock) << "the one that is lent out stays";
}

#endif // ROUNDTABLE_HAS_FFMPEG
