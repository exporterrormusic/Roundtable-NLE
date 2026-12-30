/*
 * test_golden_frames.cpp ÃƒÂ¢Ã¢â€šÂ¬Ã¢â‚¬Â whole-timeline pixel regression harness.
 *
 * Builds synthetic projects in code, renders chosen frames through the real
 * compositor and checks them three ways:
 *   1. frame identity ÃƒÂ¢Ã¢â€šÂ¬Ã¢â‚¬Â every source video frame carries its index as a
 *      stripe barcode, read back from the composited output (exact on any
 *      machine: catches clip-start jitter, cadence, trim and cut mistakes);
 *   2. preview == export ÃƒÂ¢Ã¢â€šÂ¬Ã¢â‚¬Â each frame is rendered by a preview compositor
 *      (the paused Program Monitor's request) and by an ExportRenderSession
 *      from the same published snapshot, and must be byte-identical when
 *      both use GPU source conversion. Software conversion is checked below;
 *   3. golden images ÃƒÂ¢Ã¢â€šÂ¬Ã¢â‚¬Â small reference PNGs in tests/golden, compared with
 *      a tolerance. These are per machine: after a GPU/driver change, or to
 *      accept an intended visual change, re-run with ROUNDTABLE_GOLDEN_UPDATE=1
 *      and review the changed PNGs before committing them.
 * Composited cases also save ÃƒÂ¢Ã¢â‚¬Â Ã¢â‚¬â„¢ load the project and must render identically.
 *
 * Failures write actual/expected/diff PNGs to ROUNDTABLE_GOLDEN_FAILURE_DIR.
 * Needs a Vulkan device; skips without one.
 */

#include <gtest/gtest.h>

#include <volk.h>

#include "CompositeService.h"
#include "ScopedSpineTestLoader.h"
#include "Constants.h"
#include "GpuContext.h"
#include "cache/FrameCache.h"
#include "decode/VideoDecoder.h"
#include "effects/Echo.h"
#include "effects/Effect.h"
#include "effects/ColorGrading.h"
#include "panels/export/ExportRenderSession.h"
#include "playback/EngineContracts.h"
#include "playback/MediaPool.h"
#include "playback/SnapshotPublisher.h"
#include "project/Project.h"
#include "project/ProjectSerializer.h"
#include "timeline/AdjustmentClip.h"
#include "timeline/GraphicClip.h"
#include "timeline/GraphicLayer.h"
#include "timeline/ImageClip.h"
#include "timeline/OpacityMask.h"
#include "timeline/SequenceClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Transition.h"
#include "timeline/VideoClip.h"

#include <QApplication>
#include <QColor>
#include <QFontDatabase>
#include <QImage>
#include <QPainter>
#include <QString>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

using namespace rt;
namespace fs = std::filesystem;

namespace {

constexpr uint32_t kW = 256, kH = 144;          // sequence == source == output
constexpr double   kSeqFps = 30.0;
constexpr int64_t  kFrameTicks = kTicksPerSecond / 30;
constexpr int      kBits = 8, kBandH = 48, kGop = 45, kVideoFrames = 240;

int64_t seconds(double s) { return static_cast<int64_t>(std::llround(s * kTicksPerSecond)); }
int64_t frames(int64_t n) { return n * kFrameTicks; }

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ Fixtures ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬

/// 256ÃƒÆ’Ã¢â‚¬â€144 MPEG-4 (GOP 45, 2 B-frames): frame i carries i as 8 stripes in
/// the top band, with a gradient below that moves with i.
bool writeIndexedVideo(const std::string& path, int fps)
{
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    if (!codec) return false;
    AVFormatContext* fmt = nullptr;
    if (avformat_alloc_output_context2(&fmt, nullptr, nullptr, path.c_str()) < 0) return false;
    AVStream* st = avformat_new_stream(fmt, nullptr);
    AVCodecContext* enc = avcodec_alloc_context3(codec);
    enc->width = kW;
    enc->height = kH;
    enc->pix_fmt = AV_PIX_FMT_YUV420P;
    enc->time_base = AVRational{1, fps};
    enc->framerate = AVRational{fps, 1};
    enc->gop_size = kGop;
    enc->max_b_frames = 2;
    enc->bit_rate = 4'000'000;
    if (fmt->oformat->flags & AVFMT_GLOBALHEADER) enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    bool ok = avcodec_open2(enc, codec, nullptr) >= 0 &&
              avcodec_parameters_from_context(st->codecpar, enc) >= 0;
    st->time_base = enc->time_base;
    ok = ok && avio_open(&fmt->pb, path.c_str(), AVIO_FLAG_WRITE) >= 0 &&
         avformat_write_header(fmt, nullptr) >= 0;

    AVFrame* frame = av_frame_alloc();
    frame->format = enc->pix_fmt;
    frame->width = kW;
    frame->height = kH;
    ok = ok && av_frame_get_buffer(frame, 0) >= 0;
    AVPacket* pkt = av_packet_alloc();
    auto drain = [&](AVFrame* in) {
        if (avcodec_send_frame(enc, in) < 0) return false;
        while (avcodec_receive_packet(enc, pkt) == 0) {
            if (pkt->duration <= 0) pkt->duration = 1;   // else the fps reads wrong
            av_packet_rescale_ts(pkt, enc->time_base, st->time_base);
            pkt->stream_index = st->index;
            if (av_interleaved_write_frame(fmt, pkt) < 0) return false;
        }
        return true;
    };
    for (int i = 0; ok && i < kVideoFrames; ++i) {
        ok = av_frame_make_writable(frame) >= 0;
        for (int y = 0; y < static_cast<int>(kH); ++y)
            for (int x = 0; x < static_cast<int>(kW); ++x) {
                uint8_t luma;
                if (y < kBandH) {
                    const int bit = x / (kW / kBits);
                    luma = ((i >> bit) & 1) ? 235 : 16;
                } else {
                    luma = static_cast<uint8_t>(32 + ((x + 2 * i) % kW) * 180 / kW);
                }
                frame->data[0][y * frame->linesize[0] + x] = luma;
            }
        for (int y = 0; y < static_cast<int>(kH) / 2; ++y)
            for (int x = 0; x < static_cast<int>(kW) / 2; ++x) {
                const bool band = y < kBandH / 2;
                frame->data[1][y * frame->linesize[1] + x] =
                    band ? 128 : static_cast<uint8_t>(64 + y * 2);
                frame->data[2][y * frame->linesize[2] + x] =
                    band ? 128 : static_cast<uint8_t>(192 - x);
            }
        frame->pts = i;
        ok = ok && drain(frame);
    }
    ok = ok && drain(nullptr) && av_write_trailer(fmt) >= 0;
    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&enc);
    if (fmt->pb) avio_closep(&fmt->pb);
    avformat_free_context(fmt);
    return ok;
}

QImage colorBars()
{
    QImage image(kW, kH, QImage::Format_ARGB32);
    const QColor bars[] = {Qt::white, Qt::yellow, Qt::cyan, Qt::green,
                           Qt::magenta, Qt::red, Qt::blue, Qt::black};
    QPainter p(&image);
    for (int i = 0; i < 8; ++i)
        p.fillRect(i * kW / 8, 0, kW / 8, kH * 2 / 3, bars[i]);
    for (int x = 0; x < static_cast<int>(kW); ++x)
        p.fillRect(x, kH * 2 / 3, 1, kH - kH * 2 / 3, QColor(x, x, x));
    return image;
}

QImage checker()
{
    QImage image(kW, kH, QImage::Format_ARGB32);
    for (int y = 0; y < static_cast<int>(kH); ++y)
        for (int x = 0; x < static_cast<int>(kW); ++x)
            image.setPixel(x, y, ((x / 16 + y / 16) & 1) ? qRgb(200, 200, 210)
                                                        : qRgb(40, 60, 110));
    return image;
}

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ Frame helpers ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬

const uint8_t* pixelAt(const CachedFrame& f, uint32_t x, uint32_t y)
{
    const uint32_t stride = f.stride ? f.stride : f.width * 4;
    return f.pixels.data() + static_cast<size_t>(y) * stride + x * 4;
}

/// Source frame index from the barcode (output == source geometry).
int frameIndexOf(const CachedFrame& f)
{
    if (f.width < kW || f.height < kH || f.pixels.empty()) return -1;
    const uint32_t stripe = kW / kBits;
    int index = 0;
    for (int bit = 0; bit < kBits; ++bit)
        if (pixelAt(f, bit * stripe + stripe / 2, kBandH / 2)[1] > 128)
            index |= 1 << bit;
    return index;
}

double meanLuma(const CachedFrame& f)
{
    double sum = 0.0;
    for (uint32_t y = 0; y < f.height; ++y)
        for (uint32_t x = 0; x < f.width; ++x) {
            const uint8_t* p = pixelAt(f, x, y);
            sum += 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
        }
    return sum / std::max<double>(1.0, double(f.width) * f.height);
}

bool samePixels(const CachedFrame& a, const CachedFrame& b)
{
    if (a.width != b.width || a.height != b.height) return false;
    for (uint32_t y = 0; y < a.height; ++y)
        if (std::memcmp(pixelAt(a, 0, y), pixelAt(b, 0, y), a.width * 4) != 0)
            return false;
    return true;
}

QImage toImage(const CachedFrame& f)
{
    const uint32_t stride = f.stride ? f.stride : f.width * 4;
    return QImage(f.pixels.data(), int(f.width), int(f.height), int(stride),
                  QImage::Format_ARGB32).copy();
}

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ Render harness (GPU, pool, both compositors) ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬

struct Harness
{
    fs::path dir;
    std::map<int, std::string> videos;           // fps ÃƒÂ¢Ã¢â‚¬Â Ã¢â‚¬â„¢ indexed video
    std::string bars, checker;
    std::shared_ptr<FrameCache> cache;
    std::unique_ptr<MediaPool> pool;
    std::unique_ptr<CompositeService> preview;
    std::unique_ptr<ExportRenderSession> exporter;
    const void* previewScene{nullptr};
};

Harness* g_harness = nullptr;
bool g_gpu = false;

class GoldenEnvironment : public ::testing::Environment
{
public:
    void SetUp() override
    {
        static int argc = 1;
        static const char* argv[] = {"test_golden_frames"};
        if (!QApplication::instance())
            new QApplication(argc, const_cast<char**>(argv));

        g_gpu = GpuContext::get().init();
        if (!g_gpu) return;
        auto* h = new Harness;
        // Per process: ctest runs each test as its own process, in parallel.
        h->dir = fs::temp_directory_path() /
                 ("roundtable_golden_fixtures_" +
                  std::to_string(QCoreApplication::applicationPid()));
        std::error_code ec;
        fs::remove_all(h->dir, ec);
        fs::create_directories(h->dir);
        for (int fps : {24, 30, 60}) {
            const auto path = (h->dir / ("indexed_" + std::to_string(fps) + ".mp4")).string();
            if (writeIndexedVideo(path, fps)) h->videos[fps] = path;
        }
        h->bars = (h->dir / "bars.png").string();
        h->checker = (h->dir / "checker.png").string();
        colorBars().save(QString::fromStdString(h->bars));
        checker().save(QString::fromStdString(h->checker));

        h->cache = std::make_shared<FrameCache>(512ull * 1024 * 1024);
        h->pool = std::make_unique<MediaPool>(h->cache);
        h->pool->onGpuContextReady();
        h->pool->setProjectFps(kSeqFps);
        h->preview = std::make_unique<CompositeService>();
        h->preview->setMediaPool(h->pool.get());
        h->preview->setPlaybackTier(ResolutionTier::Full);
        ExportRenderSession::Dependencies deps;
        deps.mediaPool = h->pool.get();
        h->exporter = std::make_unique<ExportRenderSession>(deps);
        g_harness = h;
    }

    void TearDown() override
    {
        if (g_harness) {
            g_harness->exporter.reset();
            g_harness->preview->shutdown();
            g_harness->preview.reset();
            g_harness->pool.reset();
            g_harness->cache.reset();
            std::error_code ec;
            fs::remove_all(g_harness->dir, ec);
            delete g_harness;
            g_harness = nullptr;
        }
        if (g_gpu) GpuContext::get().shutdown();
    }
};

[[maybe_unused]] auto* const g_env =
    ::testing::AddGlobalTestEnvironment(new GoldenEnvironment);

#define REQUIRE_GPU()                                                         \
    do {                                                                      \
        if (!g_harness) GTEST_SKIP() << "No Vulkan device";                   \
    } while (0)

/// A project under test plus the publisher that snapshots it, as the app has.
struct Scene
{
    std::unique_ptr<Project> project;
    SnapshotPublisher publisher;
    std::shared_ptr<RenderSnapshot> exportSnapshot;

    Scene() : project(std::make_unique<Project>())
    {
        for (size_t i = 0; i < project->sequenceCount(); ++i) setup(*project->sequence(i));
    }
    explicit Scene(std::unique_ptr<Project> loaded) : project(std::move(loaded)) {}

    static void setup(Timeline& seq)
    {
        seq.settings().setResolution(kW, kH);
        seq.settings().setFrameRate(kSeqFps);
    }
    Timeline& seq(size_t i = 0) { return *project->sequence(i); }
    /// `count` video tracks, returned bottom-up ([0] = V1). Track lists run
    /// top to bottom and addVideoTrack appends below, so create top-first.
    std::vector<Track*> videoTracks(int count, Timeline* in = nullptr)
    {
        Timeline& target = in ? *in : seq();
        std::vector<Track*> tracks(static_cast<size_t>(count));
        for (int i = count; i >= 1; --i)
            tracks[static_cast<size_t>(i - 1)] = target.addVideoTrack("V" + std::to_string(i));
        return tracks;
    }
    Timeline& addSequence(const std::string& name)
    {
        Timeline* s = project->addSequence(name);
        setup(*s);
        return *s;
    }

    /// Snapshot after the scene is built (or changed).
    void publish()
    {
        publisher.bind(project.get(), &seq());
        publisher.publish();
        exportSnapshot = std::make_shared<RenderSnapshot>(*publisher.latest());
        // Match the hardware encoder's source conversion to the preview.
        // Keep the byte-for-byte comparison independent of swscale rounding.
        exportSnapshot->gpuSourceConvert = true;
        exportSnapshot->rangeStartTick = 0;
        exportSnapshot->rangeEndTick = seconds(30);
    }
};

std::shared_ptr<CachedFrame> renderPreview(Scene& scene, int64_t tick, std::string* why)
{
    auto& h = *g_harness;
    if (h.previewScene != &scene) {
        h.preview->setProject(scene.project.get());
        h.preview->setTimeline(&scene.seq());
        h.preview->setSnapshotPublisher(&scene.publisher);
        h.preview->invalidateCacheDirect();
        h.previewScene = &scene;
    }
    // The paused Program Monitor's request (TimelineWorkspace::renderFrame),
    // read back to the CPU like its Export Frame: a GPU-display frame has no
    // readback, and the composite work is the same either way.
    RenderRequest request;
    request.type = RenderRequestType::Still;
    request.quality = RenderQuality::Full;
    request.exactness = RenderExactness::ExactRequired;
    request.timelineTick = tick;
    request.outputWidth = kW;
    request.outputHeight = kH;
    request.stillFrame = true;
    request.preferGpuOutput = false;
    request.caller = "test_golden_frames";
    // Still requests never block on decode: a miss shows a nearby cached
    // frame (marked provisional) while the exact one decodes, and the monitor
    // keeps re-rendering the tick ÃƒÂ¢Ã¢â€šÂ¬Ã¢â‚¬Â so does this.
    RenderResult result;
    for (int attempt = 0; attempt < 400; ++attempt) {
        result = h.preview->renderFrame(request);
        if (result.status != RenderResultStatus::Pending &&
            !result.diagnostics.provisionalSource)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (result.diagnostics.provisionalSource) {
        *why = "preview still provisional after 4 s";
        return nullptr;
    }
    if (!result.frame || !result.frame->ensurePixels()) {
        *why = "preview " + std::string(toString(result.status)) +
               ": " + result.diagnostics.warning;
        return nullptr;
    }
    return result.frame;
}

std::shared_ptr<CachedFrame> renderExport(Scene& scene, int64_t tick, std::string* why)
{
    auto& h = *g_harness;
    if (!scene.exportSnapshot) scene.publish();
    for (int attempt = 0; attempt < 400; ++attempt) {
        const auto preflight = h.exporter->preflight(scene.exportSnapshot);
        if (preflight.status == RenderResultStatus::Ready) break;
        if (preflight.status != RenderResultStatus::Pending) {
            *why = "export preflight: " + preflight.warning;
            return nullptr;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto result = h.exporter->renderFrame(scene.exportSnapshot, tick, kW, kH,
                                                /*scrubMode=*/false, /*preserveAlpha=*/false);
    if (!result.frame || !result.frame->ensurePixels()) {
        *why = "export " + std::string(toString(result.status)) +
               ": " + result.diagnostics.warning;
        return nullptr;
    }
    return result.frame;
}

/// Render through both paths; they must agree byte for byte. Returns the
/// export frame (null on failure, with a recorded test failure).
std::shared_ptr<CachedFrame> renderBoth(Scene& scene, int64_t tick)
{
    if (!scene.exportSnapshot) scene.publish();
    std::string why;
    auto exported = renderExport(scene, tick, &why);
    EXPECT_NE(exported, nullptr) << "tick " << tick << ": " << why;
    auto previewed = renderPreview(scene, tick, &why);
    EXPECT_NE(previewed, nullptr) << "tick " << tick << ": " << why;
    if (!exported || !previewed) return nullptr;
    if (!samePixels(*exported, *previewed)) {
        int maxDiff = 0;
        size_t differing = 0;
        for (uint32_t y = 0; y < exported->height; ++y)
            for (uint32_t x = 0; x < exported->width; ++x) {
                const uint8_t* a = pixelAt(*exported, x, y);
                const uint8_t* b = pixelAt(*previewed, x, y);
                int m = 0;
                for (int c = 0; c < 4; ++c) m = std::max(m, std::abs(a[c] - b[c]));
                if (m) ++differing;
                maxDiff = std::max(maxDiff, m);
            }
        ADD_FAILURE() << "preview and export differ at frame " << tick / kFrameTicks
                      << ": " << differing << " pixels, max channel diff " << maxDiff
                      << ", barcode export=" << frameIndexOf(*exported)
                      << " preview=" << frameIndexOf(*previewed);
    }
    return exported;
}

/// Save ÃƒÂ¢Ã¢â‚¬Â Ã¢â‚¬â„¢ load ÃƒÂ¢Ã¢â‚¬Â Ã¢â‚¬â„¢ render: must match the original export render exactly.
/// Export the same tick as NV12 (an 8-bit 4:2:0 encoder's format): the GPU
/// conversion of the composite must equal the CPU encoder's conversion of the
/// BGRA export frame within one code value (test_rgb_to_nv12 pins the
/// converter; this pins the export plumbing, nested composites included).
void expectNv12MatchesBgra(Scene& scene, int64_t tick, const CachedFrame& bgra)
{
    auto& h = *g_harness;
    if (!scene.exportSnapshot) scene.publish();
    auto nv12Snapshot = std::make_shared<RenderSnapshot>(*scene.exportSnapshot);
    nv12Snapshot->outputFormat = RenderOutputFormat::Nv12;
    const auto result = h.exporter->renderFrame(nv12Snapshot, tick, kW, kH,
                                                /*scrubMode=*/false, /*preserveAlpha=*/false);
    ASSERT_TRUE(result.frame) << toString(result.status);
    const CachedFrame& frame = *result.frame;
    ASSERT_TRUE(frame.hasNv12()) << "export did not come back as NV12";
    EXPECT_TRUE(frame.pixels.empty());
    ASSERT_GE(frame.nv12Stride, kW);

    // The CPU path: swscale BGRA -> NV12, BT.709, as FfmpegEncoderBase sets it up.
    std::vector<uint8_t> want(static_cast<size_t>(kW) * kH * 3 / 2);
    SwsContext* sws = sws_getContext(kW, kH, AV_PIX_FMT_BGRA, kW, kH, AV_PIX_FMT_NV12,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    ASSERT_NE(sws, nullptr);
    const int* bt709 = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(sws, bt709, 1, bt709, 0, 0, 1 << 16, 1 << 16);
    const uint8_t* src[] = {bgra.pixels.data()};
    const int srcStride[] = {static_cast<int>(bgra.stride ? bgra.stride : kW * 4)};
    uint8_t* dst[] = {want.data(), want.data() + kW * kH};
    const int dstStride[] = {static_cast<int>(kW), static_cast<int>(kW)};
    sws_scale(sws, src, srcStride, 0, kH, dst, dstStride);
    sws_freeContext(sws);

    int worst = 0;
    for (uint32_t row = 0; row < kH * 3 / 2; ++row)
        for (uint32_t x = 0; x < kW; ++x)
            worst = std::max(worst, std::abs(frame.nv12.get()[row * frame.nv12Stride + x] -
                                             want[row * kW + x]));
    EXPECT_LE(worst, 1) << "NV12 export differs from the BGRA export's conversion";
}

void expectRoundTrip(Scene& scene, int64_t tick, const CachedFrame& original)
{
    ProjectSerializer serializer;
    const auto bytes = serializer.serialize(*scene.project);
    auto loaded = serializer.deserialize(bytes);
    ASSERT_NE(loaded, nullptr) << "deserialize failed";
    Scene copy(std::move(loaded));
    copy.publish();
    std::string why;
    auto frame = renderExport(copy, tick, &why);
    ASSERT_NE(frame, nullptr) << why;
    EXPECT_TRUE(samePixels(*frame, original))
        << "the saved and reloaded project renders differently at tick " << tick;
}

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ Golden images ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬

bool updateGoldens()
{
    const char* v = std::getenv("ROUNDTABLE_GOLDEN_UPDATE");
    return v && *v && std::string(v) != "0";
}

void expectGolden(const CachedFrame& frame, const std::string& name)
{
    const fs::path golden = fs::path(ROUNDTABLE_GOLDEN_DIR) / (name + ".png");
    const QImage actual = toImage(frame);
    if (updateGoldens()) {
        fs::create_directories(golden.parent_path());
        EXPECT_TRUE(actual.save(QString::fromStdWString(golden.wstring())))
            << "could not write " << golden.string();
        return;
    }
    QImage expected(QString::fromStdWString(golden.wstring()));
    if (expected.isNull()) {
        ADD_FAILURE() << "no golden image " << golden.string()
                      << " ÃƒÂ¢Ã¢â€šÂ¬Ã¢â‚¬Â run with ROUNDTABLE_GOLDEN_UPDATE=1 and review it";
        return;
    }
    expected = expected.convertToFormat(QImage::Format_ARGB32);

    bool sizeMatches = expected.size() == actual.size();
    int maxDiff = 0;
    size_t over1 = 0;
    QImage diff(actual.size(), QImage::Format_ARGB32);
    if (sizeMatches) {
        for (int y = 0; y < actual.height(); ++y) {
            const auto* a = reinterpret_cast<const QRgb*>(actual.constScanLine(y));
            const auto* e = reinterpret_cast<const QRgb*>(expected.constScanLine(y));
            auto* d = reinterpret_cast<QRgb*>(diff.scanLine(y));
            for (int x = 0; x < actual.width(); ++x) {
                const int dr = std::abs(qRed(a[x]) - qRed(e[x]));
                const int dg = std::abs(qGreen(a[x]) - qGreen(e[x]));
                const int db = std::abs(qBlue(a[x]) - qBlue(e[x]));
                const int m = std::max({dr, dg, db});
                maxDiff = std::max(maxDiff, m);
                if (m > 1) ++over1;
                d[x] = qRgb(std::min(255, dr * 8), std::min(255, dg * 8), std::min(255, db * 8));
            }
        }
    }
    const size_t pixels = size_t(actual.width()) * actual.height();
    const bool ok = sizeMatches && maxDiff <= 3 && over1 * 1000 <= pixels;
    if (ok) return;

    const fs::path out = fs::path(ROUNDTABLE_GOLDEN_FAILURE_DIR);
    fs::create_directories(out);
    actual.save(QString::fromStdWString((out / (name + "_actual.png")).wstring()));
    expected.save(QString::fromStdWString((out / (name + "_expected.png")).wstring()));
    if (sizeMatches)
        diff.save(QString::fromStdWString((out / (name + "_diff.png")).wstring()));
    ADD_FAILURE() << "golden mismatch: " << name << " (max channel diff " << maxDiff
                  << ", " << over1 << " of " << pixels << " pixels off by >1"
                  << (sizeMatches ? "" : ", size differs") << ")\n  see "
                  << (out / name).string() << "_{actual,expected,diff}.png";
}

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ Scene builders ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬

VideoClip* addIndexedVideo(Track& track, int fps, int64_t timelineIn,
                           int64_t duration, int64_t sourceInFrames = 0,
                           double speed = 1.0)
{
    auto clip = std::make_unique<VideoClip>(g_harness->videos.at(fps));
    clip->setSourceFps(fps);
    clip->setSourceDuration(kVideoFrames * kTicksPerSecond / fps);
    clip->setSourceMetadata(kW, kH, 0);
    clip->setHasAudio(false);
    clip->setTimelineIn(timelineIn);
    clip->setDuration(duration);
    clip->setSourceIn(sourceInFrames * kTicksPerSecond / fps);
    clip->setSpeed(speed);
    return static_cast<VideoClip*>(track.addClip(std::move(clip)));
}

ImageClip* addImage(Track& track, const std::string& path, int64_t timelineIn,
                    int64_t duration)
{
    auto clip = std::make_unique<ImageClip>(path);
    clip->setSourceResolution(kW, kH);
    clip->setTimelineIn(timelineIn);
    clip->setDuration(duration);
    return static_cast<ImageClip*>(track.addClip(std::move(clip)));
}

/// Source frame a clip should show at `tick`, computed independently of the
/// app's mapping: rounded source position, clamped to the file.
int expectedFrame(const VideoClip& clip, int64_t tick)
{
    const double srcTicks = double(clip.sourceIn()) +
                            double(tick - clip.timelineIn()) * clip.speed();
    const auto frame = std::llround(srcTicks / kTicksPerSecond * clip.sourceFps());
    return int(std::clamp<long long>(frame, 0, kVideoFrames - 1));
}

/// Render `ticks` in order (as an export walks the timeline) and check every
/// frame shows the source frame `clipAt(tick)` should show.
void expectFrames(Scene& scene, const std::vector<int64_t>& ticks,
                  const std::function<const VideoClip*(int64_t)>& clipAt)
{
    for (int64_t tick : ticks) {
        auto frame = renderBoth(scene, tick);
        if (!frame) return;
        const VideoClip* clip = clipAt(tick);
        if (!clip) {
            EXPECT_LT(meanLuma(*frame), 2.0) << "gap at frame " << tick / kFrameTicks
                                             << " is not black";
            continue;
        }
        EXPECT_EQ(frameIndexOf(*frame), expectedFrame(*clip, tick))
            << "sequence frame " << tick / kFrameTicks;
    }
}

std::vector<int64_t> frameRange(int64_t first, int64_t last)
{
    std::vector<int64_t> ticks;
    for (int64_t f = first; f <= last; ++f) ticks.push_back(frames(f));
    return ticks;
}

std::string sanitize(std::string s)
{
    for (char& c : s)
        c = std::isalnum(static_cast<unsigned char>(c))
            ? char(std::tolower(static_cast<unsigned char>(c))) : '_';
    return s;
}

/// Move every parameter well off its default so the effect visibly acts.
void driveParams(Effect& effect)
{
    for (size_t i = 0; i < effect.paramCount(); ++i) {
        auto& p = effect.param(i);
        p.track.writeValue(0, p.minVal + 0.7f * (p.maxVal - p.minVal));
    }
}

} // namespace

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ A. Frame identity ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬

TEST(GoldenFrames, SoftwareConversionMatchesPreviewWithinOneCodeValue)
{
    REQUIRE_GPU();
    Scene scene;
    auto* track = scene.seq().addVideoTrack("V1");
    addIndexedVideo(*track, 30, 0, frames(kVideoFrames));
    scene.publish();
    scene.exportSnapshot->gpuSourceConvert = false;
    // Export first, before the monitor can populate the shared frame cache.
    std::string why;
    const auto exported = renderExport(scene, frames(37), &why);
    ASSERT_TRUE(exported) << why;
    const auto previewed = renderPreview(scene, frames(37), &why);
    ASSERT_TRUE(previewed) << why;
    EXPECT_EQ(frameIndexOf(*exported), 37);
    EXPECT_EQ(frameIndexOf(*previewed), 37);
    ASSERT_EQ(exported->width, previewed->width);
    ASSERT_EQ(exported->height, previewed->height);
    int maxDiff = 0;
    for (uint32_t y = 0; y < exported->height; ++y)
        for (uint32_t x = 0; x < exported->width; ++x) {
            const auto* a = pixelAt(*exported, x, y);
            const auto* b = pixelAt(*previewed, x, y);
            for (int c = 0; c < 4; ++c)
                maxDiff = std::max(maxDiff, std::abs(a[c] - b[c]));
        }
    EXPECT_LE(maxDiff, 1);
}

TEST(GoldenFrames, PlainClipShowsEverySourceFrameInOrder)
{
    REQUIRE_GPU();
    Scene scene;
    auto* v1 = scene.seq().addVideoTrack("V1");
    auto* clip = addIndexedVideo(*v1, 30, 0, frames(kVideoFrames));
    // Sequential through the first GOP boundary (45), then jumps.
    auto ticks = frameRange(0, 60);
    for (int64_t f : {120, 44, 45, 46, 239}) ticks.push_back(frames(f));
    expectFrames(scene, ticks, [&](int64_t) { return clip; });
}

TEST(GoldenFrames, TrimmedClipStartsExactlyOnItsInPoint)
{
    REQUIRE_GPU();
    Scene scene;
    auto* v1 = scene.seq().addVideoTrack("V1");
    // In point 37 (mid-GOP), placed at 1 s, after a gap.
    auto* clip = addIndexedVideo(*v1, 30, seconds(1), frames(60), 37);
    expectFrames(scene, frameRange(25, 50), [&](int64_t tick) {
        return tick >= clip->timelineIn() ? clip : nullptr;
    });
}

TEST(GoldenFrames, SpeedChangesMapSourceFrames)
{
    REQUIRE_GPU();
    Scene scene;
    auto* v1 = scene.seq().addVideoTrack("V1");
    auto* slow = addIndexedVideo(*v1, 30, 0, frames(40), 10, 0.5);
    auto* fast = addIndexedVideo(*v1, 30, frames(40), frames(40), 20, 2.0);
    expectFrames(scene, frameRange(0, 79), [&](int64_t tick) {
        return tick < fast->timelineIn() ? slow : fast;
    });
}

TEST(GoldenFrames, ForeignFrameRatesFollowCadence)
{
    REQUIRE_GPU();
    Scene scene;
    auto* v1 = scene.seq().addVideoTrack("V1");
    auto* film = addIndexedVideo(*v1, 24, 0, frames(45));         // 24p in 30p
    auto* high = addIndexedVideo(*v1, 60, frames(45), frames(45)); // 60p in 30p
    expectFrames(scene, frameRange(0, 89), [&](int64_t tick) {
        return tick < high->timelineIn() ? film : high;
    });
}

TEST(GoldenFrames, CutsBetweenUsesOfOneSourceLandExactly)
{
    REQUIRE_GPU();
    Scene scene;
    auto* v1 = scene.seq().addVideoTrack("V1");
    // Late section, then a backward jump to an early one, then forward past
    // where the first use was.
    auto* first = addIndexedVideo(*v1, 30, 0, frames(20), 150);
    auto* second = addIndexedVideo(*v1, 30, frames(20), frames(20), 12);
    auto* third = addIndexedVideo(*v1, 30, frames(40), frames(20), 200);
    expectFrames(scene, frameRange(0, 59), [&](int64_t tick) -> const VideoClip* {
        if (tick < second->timelineIn()) return first;
        if (tick < third->timelineIn()) return second;
        return third;
    });
}

// The paused monitor's decode pattern (seek, short forward jump, single
// steps) must land on the same pictures on the hardware decoder as on
// software.
TEST(GoldenFrames, HardwareDecoderStepsLikeSoftware)
{
    REQUIRE_GPU();
    auto barcode = [](VideoDecoder& d, const DecodedFrame& f) {
        DecodedFrame cpu;
        const DecodedFrame* use = &f;
        if (f.isHardware) {
            if (!d.transferHardwareFrame(f, cpu)) return -1;
            use = &cpu;
        }
        int index = 0;
        const uint8_t* row = use->data[0] + (kBandH / 2) * use->linesize[0];
        for (int bit = 0; bit < kBits; ++bit)
            if (row[bit * (kW / kBits) + kW / kBits / 2] > 128) index |= 1 << bit;
        return index;
    };
    for (bool software : {true, false}) {
        SCOPED_TRACE(software ? "software" : "hardware");
        VideoDecoder d;
        ASSERT_TRUE(d.open(g_harness->videos.at(30), software));
        DecodedFrame f;
        ASSERT_TRUE(d.seek(13 / 30.0, SeekMode::Precise));
        ASSERT_TRUE(d.decodeNext(f));
        EXPECT_EQ(barcode(d, f), 13) << "after a seek";
        ASSERT_TRUE(d.advanceTo(30 / 30.0));
        ASSERT_TRUE(d.decodeNext(f));
        EXPECT_EQ(barcode(d, f), 30) << "after a forward jump";
        for (int i = 31; i < 36; ++i) {
            ASSERT_TRUE(d.decodeNext(f));
            EXPECT_EQ(barcode(d, f), i) << "single step";
        }
    }
}

// Still requests never wait for a decode: a miss is answered with a nearby
// cached frame. Every such answer must say it is provisional, or the monitor
// (and this harness) would take it as the exact frame. The fast path that
// hands back a lone full-frame source used to drop the mark.
TEST(GoldenFrames, StandInPreviewFramesAreMarkedProvisional)
{
    REQUIRE_GPU();
    Scene scene;
    auto* v1 = scene.seq().addVideoTrack("V1");
    auto* clip = addIndexedVideo(*v1, 30, 0, frames(kVideoFrames));
    scene.publish();
    auto& h = *g_harness;
    h.preview->setProject(scene.project.get());
    h.preview->setTimeline(&scene.seq());
    h.preview->setSnapshotPublisher(&scene.publisher);
    h.preview->invalidateCacheDirect();
    h.previewScene = &scene;

    size_t standIns = 0;
    for (int64_t f = 0; f < 90; ++f) {
        RenderRequest request;
        request.type = RenderRequestType::Still;
        request.quality = RenderQuality::Full;
        request.exactness = RenderExactness::ExactRequired;
        request.timelineTick = frames(f);
        request.outputWidth = kW;
        request.outputHeight = kH;
        request.stillFrame = true;
        const auto result = h.preview->renderFrame(request);   // one pass only
        if (!result.frame || !result.frame->ensurePixels()) continue;
        if (frameIndexOf(*result.frame) == expectedFrame(*clip, frames(f))) continue;
        ++standIns;
        EXPECT_TRUE(result.diagnostics.provisionalSource)
            << "frame " << f << " shows source frame " << frameIndexOf(*result.frame)
            << " but is not marked provisional";
    }
    std::cout << "[golden] stand-in answers in a 90-frame step: " << standIns << std::endl;
}

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ B. Transitions ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬

namespace {

struct TransitionScene
{
    Scene scene;
    Clip* left{nullptr};
    Clip* right{nullptr};
};

/// Bars [0, 2 s) then checker [2 s, 4 s), optionally with a transition at
/// the edit point.
void buildCut(TransitionScene& s, const TransitionType* type)
{
    auto* v1 = s.scene.seq().addVideoTrack("V1");
    s.left = addImage(*v1, g_harness->bars, 0, seconds(2));
    s.right = addImage(*v1, g_harness->checker, seconds(2), seconds(2));
    if (type) {
        Transition t;
        t.type = *type;
        t.duration = seconds(1);
        t.leftClipId = s.left->id();
        t.rightClipId = s.right->id();
        t.editPointTick = seconds(2);
        v1->addTransition(t);
    }
}

} // namespace

TEST(GoldenFrames, TransitionsAtStartMiddleAndEnd)
{
    REQUIRE_GPU();
    TransitionScene plain;
    buildCut(plain, nullptr);
    const int64_t start = seconds(1.5), end = seconds(2.5);
    auto beforeCut = renderBoth(plain.scene, start - kFrameTicks);
    auto afterCut = renderBoth(plain.scene, end);
    ASSERT_TRUE(beforeCut && afterCut);

    const std::pair<TransitionType, const char*> types[] = {
        {TransitionType::CrossDissolve, "cross_dissolve"},
        {TransitionType::DipToBlack, "dip_to_black"},
        {TransitionType::WipeLeft, "wipe_left"},
        {TransitionType::PushLeft, "push_left"},
    };
    for (const auto& [type, name] : types) {
        SCOPED_TRACE(name);
        TransitionScene s;
        buildCut(s, &type);
        // Outside the transition the cut renders exactly as without it.
        auto before = renderBoth(s.scene, start - kFrameTicks);
        auto after = renderBoth(s.scene, end);
        ASSERT_TRUE(before && after);
        EXPECT_TRUE(samePixels(*before, *beforeCut)) << "frame before the transition changed";
        EXPECT_TRUE(samePixels(*after, *afterCut)) << "frame after the transition changed";
        const std::pair<int64_t, const char*> samples[] = {
            {start, "start"}, {seconds(2), "middle"}, {end - kFrameTicks, "last"}};
        for (const auto& [tick, when] : samples) {
            auto frame = renderBoth(s.scene, tick);
            ASSERT_TRUE(frame);
            expectGolden(*frame, std::string("transition_") + name + "_" + when);
        }
        auto mid = renderBoth(s.scene, seconds(2));
        ASSERT_TRUE(mid);
        expectRoundTrip(s.scene, seconds(2), *mid);
    }
}

// A dissolve from a clip to the same clip with a mask: outside the mask the
// picture must fade away over the whole transition, not cut at its end.
TEST(GoldenFrames, DissolveToTheSameClipWithAMask)
{
    REQUIRE_GPU();
    OpacityMask ellipse;
    ellipse.shape = MaskShape::Ellipse;
    ellipse.base.width = 0.4f;
    ellipse.base.height = 0.4f;
    auto regionLuma = [](const CachedFrame& f, uint32_t x0, uint32_t y0) {
        double sum = 0.0;
        for (uint32_t y = y0; y < y0 + 16; ++y)
            for (uint32_t x = x0; x < x0 + 16; ++x) {
                const uint8_t* p = pixelAt(f, x, y);
                sum += 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
            }
        return sum / 256.0;
    };
    const uint32_t cx = kW / 2 - 8, cy = kH / 2 - 8;

    for (const bool maskIncoming : {true, false}) {
        SCOPED_TRACE(maskIncoming ? "masked clip comes in" : "masked clip goes out");
        Scene scene;
        auto* v1 = scene.seq().addVideoTrack("V1");
        auto* left = addImage(*v1, g_harness->bars, 0, seconds(2));
        auto* right = addImage(*v1, g_harness->bars, seconds(2), seconds(2));
        (maskIncoming ? right : left)->addMask(ellipse);
        Transition t;
        t.type = TransitionType::CrossDissolve;
        t.duration = seconds(1);
        t.leftClipId = left->id();
        t.rightClipId = right->id();
        t.editPointTick = seconds(2);
        v1->addTransition(t);

        const int64_t start = seconds(1.5);
        auto open = renderBoth(scene, maskIncoming ? start - kFrameTicks : seconds(2.5));
        ASSERT_TRUE(open);
        const double cornerOpen = regionLuma(*open, 4, 4);
        const double centreOpen = regionLuma(*open, cx, cy);
        ASSERT_GT(cornerOpen, 40.0);

        for (int i = 0; i < 30; i += 5) {
            SCOPED_TRACE("transition frame " + std::to_string(i));
            auto frame = renderBoth(scene, start + frames(i));
            ASSERT_TRUE(frame);
            const double p = i / 30.0;
            const double visible = maskIncoming ? 1.0 - p : p;
            EXPECT_NEAR(regionLuma(*frame, 4, 4), cornerOpen * visible, 3.0);
            EXPECT_NEAR(regionLuma(*frame, cx, cy), centreOpen, 2.0);
        }
    }
}

namespace {

/// A half-size clip crossing the frame, with four echoes behind it.
void addEchoTrail(Clip& clip, EchoOperator op, float decay)
{
    clip.scaleX().setDefaultValue(0.5f);
    clip.scaleY().setDefaultValue(0.5f);
    clip.positionX().addKeyframe(0, -400.0f);
    clip.positionX().addKeyframe(seconds(2), 400.0f);
    auto echo = createEffect(EffectType::Echo);
    echo->param(0).track.setDefaultValue(-0.1f);
    echo->param(1).track.setDefaultValue(4.0f);
    echo->param(2).track.setDefaultValue(1.0f);
    echo->param(3).track.setDefaultValue(decay);
    echo->param(4).track.setDefaultValue(static_cast<float>(op));
    clip.effects().addEffect(std::move(echo));
}

} // namespace

// A clip must look the same inside a transition as outside it: no jump on the
// first or last frame in opacity, blend mode, mask, crop or motion blur.
TEST(GoldenFrames, TransitionsKeepEachClipsOwnLook)
{
    REQUIRE_GPU();
    using Setup = std::function<void(Clip&, bool isLeft)>;
    const std::pair<const char*, Setup> looks[] = {
        {"opacity", [](Clip& c, bool isLeft) {
             c.opacity().setDefaultValue(isLeft ? 0.5f : 0.3f); }},
        {"same blend mode", [](Clip& c, bool) { c.setBlendMode(1); }},
        {"different blend modes", [](Clip& c, bool isLeft) {
             c.setBlendMode(isLeft ? 1 : 2); }},
        {"blend mode into normal", [](Clip& c, bool isLeft) {
             if (isLeft) c.setBlendMode(7); }},
        {"normal into half-strength blend mode", [](Clip& c, bool isLeft) {
             if (!isLeft) { c.setBlendMode(4); c.opacity().setDefaultValue(0.5f); } }},
        {"mask and crop", [](Clip& c, bool isLeft) {
             if (isLeft) { c.setCrop(10.0f, 20.0f, 5.0f, 15.0f); return; }
             OpacityMask ellipse;
             ellipse.shape = MaskShape::Ellipse;
             ellipse.base.width = 0.6f;
             ellipse.base.height = 0.6f;
             c.addMask(ellipse); }},
        {"motion blur", [](Clip& c, bool isLeft) {
             c.shutterAngle().setDefaultValue(360.0f);
             c.positionX().addKeyframe(0, isLeft ? -400.0f : 400.0f);
             c.positionX().addKeyframe(seconds(2), isLeft ? 400.0f : -400.0f); }},
        {"echo on both", [](Clip& c, bool isLeft) {
             addEchoTrail(c, isLeft ? EchoOperator::Add : EchoOperator::Screen, 0.5f); }},
        {"see-through echo into a plain clip", [](Clip& c, bool isLeft) {
             if (!isLeft) return;
             c.opacity().setDefaultValue(0.6f);
             addEchoTrail(c, EchoOperator::CompositeInBack, 0.7f); }},
        {"plain clip into an echo with a blend mode", [](Clip& c, bool isLeft) {
             if (isLeft) return;
             c.setBlendMode(1);
             addEchoTrail(c, EchoOperator::Maximum, 1.0f); }},
    };
    const TransitionType types[] = {
        TransitionType::CrossDissolve, TransitionType::FilmDissolve,
        TransitionType::AdditiveDissolve, TransitionType::DipToBlack,
        TransitionType::DipToWhite, TransitionType::PushLeft,
        TransitionType::Zoom};
    const int64_t start = seconds(1.5), mid = seconds(2), last = seconds(2.5) - 1;

    auto maxDiff = [](const CachedFrame& got, auto&& expected) {
        double worst = 0.0;
        for (uint32_t y = 0; y < got.height; ++y)
            for (uint32_t x = 0; x < got.width; ++x)
                for (int c = 0; c < 3; ++c)
                    worst = std::max(worst, std::abs(
                        pixelAt(got, x, y)[c] - expected(x, y, c)));
        return worst;
    };

    for (const auto& [name, setup] : looks) {
        SCOPED_TRACE(name);
        // Each clip alone over the background, without a transition.
        auto alone = [&](bool isLeft, int64_t tick) {
            Scene scene;
            const auto tracks = scene.videoTracks(2);
            addImage(*tracks[0], g_harness->checker, 0, seconds(4));
            // Long enough to still be on screen at the edit point; the clip
            // keeps its own start, so its keyframes land at the same time.
            auto* clip = isLeft
                ? addImage(*tracks[1], g_harness->bars, 0, seconds(4))
                : addImage(*tracks[1], g_harness->bars, seconds(2), seconds(2));
            setup(*clip, isLeft);
            return renderBoth(scene, tick);
        };
        auto leftStart = alone(true, start), leftMid = alone(true, mid);
        auto rightMid = alone(false, mid), rightLast = alone(false, last);
        ASSERT_TRUE(leftStart && leftMid && rightMid && rightLast);

        for (const TransitionType type : types) {
            SCOPED_TRACE("transition type " + std::to_string(static_cast<int>(type)));
            Scene scene;
            const auto tracks = scene.videoTracks(2);
            addImage(*tracks[0], g_harness->checker, 0, seconds(4));
            auto* left = addImage(*tracks[1], g_harness->bars, 0, seconds(2));
            auto* right = addImage(*tracks[1], g_harness->bars, seconds(2), seconds(2));
            setup(*left, true);
            setup(*right, false);
            Transition t;
            t.type = type;
            t.duration = seconds(1);
            t.leftClipId = left->id();
            t.rightClipId = right->id();
            t.editPointTick = seconds(2);
            tracks[1]->addTransition(t);

            auto first = renderBoth(scene, start);
            auto end = renderBoth(scene, last);
            ASSERT_TRUE(first && end);
            EXPECT_LE(maxDiff(*first, [&](auto x, auto y, int c) {
                return double(pixelAt(*leftStart, x, y)[c]); }), 2.0) << "first frame jumps";
            EXPECT_LE(maxDiff(*end, [&](auto x, auto y, int c) {
                return double(pixelAt(*rightLast, x, y)[c]); }), 2.0) << "last frame jumps";
            if (type == TransitionType::CrossDissolve) {
                auto middle = renderBoth(scene, mid);
                ASSERT_TRUE(middle);
                EXPECT_LE(maxDiff(*middle, [&](auto x, auto y, int c) {
                    return 0.5 * (pixelAt(*leftMid, x, y)[c] +
                                  pixelAt(*rightMid, x, y)[c]); }), 3.0)
                    << "halfway is not the average of the two clips";
            }
        }
    }
}

// Echo makes one picture out of the clip and its copies; the tracks below and
// the clip's own fades only ever see that finished picture.
TEST(GoldenFrames, EchoIsOnePicture)
{
    REQUIRE_GPU();
    for (const EchoOperator op : {EchoOperator::Add, EchoOperator::Maximum,
                                  EchoOperator::Minimum, EchoOperator::Screen,
                                  EchoOperator::CompositeInBack,
                                  EchoOperator::CompositeInFront}) {
        SCOPED_TRACE("operator " + std::to_string(static_cast<int>(op)));
        // An opaque clip that fills the frame hides the track below, however
        // weak its echoes are.
        auto fullFrame = [&](bool background) {
            Scene scene;
            const auto tracks = scene.videoTracks(2);
            if (background) addImage(*tracks[0], g_harness->checker, 0, seconds(4));
            auto* clip = addImage(*tracks[1], g_harness->bars, 0, seconds(4));
            auto echo = createEffect(EffectType::Echo);
            echo->param(0).track.setDefaultValue(-0.1f);
            echo->param(1).track.setDefaultValue(2.0f);
            echo->param(3).track.setDefaultValue(0.5f);
            echo->param(4).track.setDefaultValue(static_cast<float>(op));
            clip->effects().addEffect(std::move(echo));
            return renderBoth(scene, seconds(1));
        };
        auto overNothing = fullFrame(false), overChecker = fullFrame(true);
        ASSERT_TRUE(overNothing && overChecker);
        EXPECT_TRUE(samePixels(*overNothing, *overChecker))
            << "the track below shows through an opaque clip";

        // Halfway through a one-sided dissolve the picture, trail included,
        // is half there.
        auto trail = [&](bool clipOn, bool dissolve) {
            Scene scene;
            const auto tracks = scene.videoTracks(2);
            addImage(*tracks[0], g_harness->checker, 0, seconds(4));
            if (clipOn) {
                auto* clip = addImage(*tracks[1], g_harness->bars, 0, seconds(2));
                addEchoTrail(*clip, op, 0.6f);
                if (dissolve) {
                    Transition t;
                    t.type = TransitionType::CrossDissolve;
                    t.duration = seconds(1);
                    t.leftClipId = clip->id();
                    t.editPointTick = seconds(2);
                    tracks[1]->addTransition(t);
                }
            }
            return renderBoth(scene, seconds(1.5));
        };
        auto background = trail(false, false), whole = trail(true, false),
             half = trail(true, true);
        ASSERT_TRUE(background && whole && half);
        EXPECT_FALSE(samePixels(*background, *whole));
        double worst = 0.0;
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 0; x < kW; ++x)
                for (int c = 0; c < 3; ++c)
                    worst = std::max(worst, std::abs(
                        pixelAt(*half, x, y)[c] -
                        0.5 * (pixelAt(*background, x, y)[c] + pixelAt(*whole, x, y)[c])));
        EXPECT_LE(worst, 2.0) << "the echoes fade differently from the clip";
    }
}

// A one-clip fade or wipe on a clip with a blend mode starts and ends without
// a jump, and the fade colour itself is not blended.
TEST(GoldenFrames, OneClipTransitionsAtHeadAndTail)
{
    REQUIRE_GPU();
    for (const int mode : {0, 1}) {
        SCOPED_TRACE("blend mode " + std::to_string(mode));
        auto render = [&](const TransitionType* type, bool head, int64_t tick) {
            Scene scene;
            const auto tracks = scene.videoTracks(2);
            addImage(*tracks[0], g_harness->checker, 0, seconds(4));
            auto* clip = addImage(*tracks[1], g_harness->bars, seconds(1), seconds(2));
            clip->setBlendMode(mode);
            if (type) {
                Transition t;
                t.type = *type;
                t.duration = seconds(1);
                (head ? t.rightClipId : t.leftClipId) = clip->id();
                t.editPointTick = head ? clip->timelineIn() : clip->timelineOut();
                tracks[1]->addTransition(t);
            }
            return renderBoth(scene, tick);
        };
        auto close = [](const CachedFrame& a, const CachedFrame& b) {
            for (uint32_t y = 0; y < a.height; ++y)
                for (uint32_t x = 0; x < a.width; ++x)
                    for (int c = 0; c < 3; ++c)
                        if (std::abs(pixelAt(a, x, y)[c] - pixelAt(b, x, y)[c]) > 2)
                            return false;
            return true;
        };
        auto clipOnly = render(nullptr, true, seconds(1.5));
        auto background = render(nullptr, true, 0);
        ASSERT_TRUE(clipOnly && background);

        const TransitionType push = TransitionType::PushLeft;
        auto headIn = render(&push, true, seconds(1));
        auto headDone = render(&push, true, seconds(2) - 1);
        auto tailIn = render(&push, false, seconds(2));
        auto tailDone = render(&push, false, seconds(3) - 1);
        ASSERT_TRUE(headIn && headDone && tailIn && tailDone);
        EXPECT_TRUE(close(*headIn, *background)) << "the clip is there before it is pushed in";
        EXPECT_TRUE(close(*headDone, *clipOnly)) << "the clip is not in place at the end";
        EXPECT_TRUE(close(*tailIn, *clipOnly)) << "the clip jumps as it starts to leave";
        EXPECT_TRUE(close(*tailDone, *background)) << "the clip has not left at the end";

        const TransitionType toWhite = TransitionType::FadeToWhite;
        auto fadeStart = render(&toWhite, false, seconds(2));
        auto fadeEnd = render(&toWhite, false, seconds(3) - 1);
        ASSERT_TRUE(fadeStart && fadeEnd);
        EXPECT_TRUE(close(*fadeStart, *clipOnly)) << "the clip jumps as the fade starts";
        EXPECT_GT(meanLuma(*fadeEnd), 250.0) << "the fade does not reach white";
    }
}

// A one-clip fade on a masked clip stays inside the mask.
TEST(GoldenFrames, FadeFromWhiteOnAMaskedClipStaysInsideTheMask)
{
    REQUIRE_GPU();
    Scene scene;
    auto* v1 = scene.seq().addVideoTrack("V1");
    auto* clip = addImage(*v1, g_harness->bars, 0, seconds(2));
    OpacityMask ellipse;
    ellipse.shape = MaskShape::Ellipse;
    ellipse.base.width = 0.4f;
    ellipse.base.height = 0.4f;
    clip->addMask(ellipse);
    Transition fade;
    fade.type = TransitionType::FadeFromWhite;
    fade.duration = seconds(1);
    fade.rightClipId = clip->id();
    v1->addTransition(fade);

    auto head = renderBoth(scene, 0);
    ASSERT_TRUE(head);
    EXPECT_LE(pixelAt(*head, 4, 4)[1], 2) << "white outside the mask";
    EXPECT_GE(pixelAt(*head, kW / 2, kH / 2)[1], 250) << "the fade does not start white";
}

TEST(GoldenFrames, FadeInStartsFromBlackOnTheClipsFirstFrame)
{
    REQUIRE_GPU();
    Scene scene;
    auto* v1 = scene.seq().addVideoTrack("V1");
    auto* clip = addImage(*v1, g_harness->bars, seconds(1), seconds(2));
    Transition fade;
    fade.type = TransitionType::FadeFromBlack;
    fade.duration = seconds(0.5);
    fade.rightClipId = clip->id();
    fade.editPointTick = clip->timelineIn();
    v1->addTransition(fade);

    // The opacity-flash bug showed the clip at full strength for one frame.
    auto head = renderBoth(scene, clip->timelineIn());
    ASSERT_TRUE(head);
    EXPECT_LT(meanLuma(*head), 8.0) << "the first frame of a fade-in is not black";
    auto mid = renderBoth(scene, clip->timelineIn() + seconds(0.25));
    ASSERT_TRUE(mid);
    expectGolden(*mid, "fade_from_black_middle");
    auto done = renderBoth(scene, clip->timelineIn() + seconds(0.5));
    ASSERT_TRUE(done);
    EXPECT_GT(meanLuma(*done), meanLuma(*mid));
}

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ C. Every video effect ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬

TEST(GoldenFrames, EveryVideoEffectAtDefaultAndDrivenParameters)
{
    REQUIRE_GPU();
    Scene bare;
    addImage(*bare.seq().addVideoTrack("V1"), g_harness->bars, 0, seconds(4));
    auto plain = renderBoth(bare, seconds(1));
    ASSERT_TRUE(plain);
    expectGolden(*plain, "source_bars");

    std::vector<std::string> unchanged;
    for (int t = 0; t < static_cast<int>(EffectType::Count); ++t) {
        const auto type = static_cast<EffectType>(t);
        if (isAudioEffect(type)) continue;
        const std::string name = std::to_string(t) + "_" + sanitize(effectTypeName(type));
        SCOPED_TRACE(name);
        for (bool driven : {false, true}) {
            Scene scene;
            auto* clip = addImage(*scene.seq().addVideoTrack("V1"),
                                  g_harness->bars, 0, seconds(4));
            auto effect = createEffect(type);
            ASSERT_NE(effect, nullptr);
            if (driven) driveParams(*effect);
            clip->effects().addEffect(std::move(effect));
            // Clip-local time 1 s: the glitch/beat clocks are deterministic.
            auto frame = renderBoth(scene, seconds(1));
            ASSERT_TRUE(frame);
            expectGolden(*frame, "effect_" + name + (driven ? "_driven" : "_default"));
            if (driven) {
                if (samePixels(*frame, *plain)) unchanged.push_back(name);
                expectRoundTrip(scene, seconds(1), *frame);
            }
        }
    }
    // Informational: effects that leave the image untouched even when driven
    // (a file-less LUT, effects needing beats). A new entry is worth a look.
    std::string list;
    for (const auto& n : unchanged) list += " " + n;
    std::cout << "[golden] effects with no visible change when driven:" << list << std::endl;
}

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ D. Compositing ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬

TEST(GoldenFrames, TransformAndOpacityKeyframes)
{
    REQUIRE_GPU();
    Scene scene;
    const auto tracks = scene.videoTracks(2);
    addImage(*tracks[0], g_harness->checker, 0, seconds(4));
    auto* top = addImage(*tracks[1], g_harness->bars, 0, seconds(4));
    top->positionX().writeValue(0, 300.0f);
    top->positionY().writeValue(0, -150.0f);
    top->scaleX().writeValue(0, 0.5f);
    top->scaleY().writeValue(0, 0.5f);
    top->rotation().writeValue(0, 30.0f);
    top->opacity().addKeyframe(0, 0.2f);
    top->opacity().addKeyframe(seconds(1), 1.0f);
    auto frame = renderBoth(scene, seconds(0.5));
    ASSERT_TRUE(frame);
    expectGolden(*frame, "transform_opacity_keyframes");
    expectRoundTrip(scene, seconds(0.5), *frame);
}

TEST(GoldenFrames, EveryBlendMode)
{
    REQUIRE_GPU();
    for (int mode = 0; mode <= 21; ++mode) {
        SCOPED_TRACE(mode);
        Scene scene;
        const auto tracks = scene.videoTracks(2);
        addImage(*tracks[0], g_harness->checker, 0, seconds(4));
        auto* top = addImage(*tracks[1], g_harness->bars, 0, seconds(4));
        top->setBlendMode(mode);
        auto frame = renderBoth(scene, seconds(1));
        ASSERT_TRUE(frame);
        expectGolden(*frame, "blend_" + std::to_string(mode));
        if (mode == 7) expectRoundTrip(scene, seconds(1), *frame);
    }
}

// Color Grading (the Color panel's effect) on a still image: each single
// Basic Correction setting changes the picture, also when it is added and
// edited after the image was already shown (the Color panel's live path).
TEST(GoldenFrames, ColorGradingChangesAStillImage)
{
    REQUIRE_GPU();
    Scene bare;
    addImage(*bare.seq().addVideoTrack("V1"), g_harness->bars, 0, seconds(4));
    auto plain = renderBoth(bare, seconds(1));
    ASSERT_TRUE(plain);

    const std::pair<size_t, float> settings[] = {
        {ColorGrading::Exposure, 2.0f},
        {ColorGrading::Saturation, 0.0f},
        {ColorGrading::Temperature, 60.0f},
        {ColorGrading::Contrast, 60.0f},
    };
    for (const auto& [param, value] : settings) {
        SCOPED_TRACE("param " + std::to_string(param));
        Scene scene;
        auto* clip = addImage(*scene.seq().addVideoTrack("V1"), g_harness->bars, 0, seconds(4));
        auto grading = std::make_unique<ColorGrading>();
        grading->param(param).track = KeyframeTrack<float>(value);
        clip->effects().addEffect(std::move(grading));
        auto frame = renderBoth(scene, seconds(1));
        ASSERT_TRUE(frame);
        EXPECT_FALSE(samePixels(*frame, *plain));
    }

    // Live: shown first, then graded in place like the Color panel does.
    Scene live;
    auto* clip = addImage(*live.seq().addVideoTrack("V1"), g_harness->bars, 0, seconds(4));
    live.publish();
    std::string why;
    auto before = renderPreview(live, seconds(1), &why);
    ASSERT_TRUE(before) << why;
    auto grading = std::make_unique<ColorGrading>();
    auto* effect = grading.get();
    clip->effects().addEffect(std::move(grading));
    effect->param(ColorGrading::Exposure).track = KeyframeTrack<float>(2.0f);
    live.publisher.markDirty(SnapshotPublisher::DirtyScope::ActiveSequence);
    live.publisher.publish();
    g_harness->preview->requestCacheInvalidation();
    auto after = renderPreview(live, seconds(1), &why);
    ASSERT_TRUE(after) << why;
    EXPECT_GT(meanLuma(*after), meanLuma(*before) + 10.0);
}

// The Program Monitor's own request: GPU display output, Auto quality, a
// large still (wider than the sequence, like a background plate) graded
// live after it was already on screen.
TEST(GoldenFrames, ColorGradingLiveOnLargeImageInGpuDisplay)
{
    REQUIRE_GPU();
    auto& h = *g_harness;
    const auto path = (h.dir / "large_gray.png").string();
    {
        QImage image(5760, 2785, QImage::Format_ARGB32);
        image.fill(QColor(110, 110, 110));
        QPainter painter(&image);
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.fillRect(0, 0, 5760, 400, QColor(0, 0, 0, 0));   // some alpha
        painter.end();
        ASSERT_TRUE(image.save(QString::fromStdString(path)));
    }

    Scene live;
    auto* image = addImage(*live.seq().addVideoTrack("V1"), path, 0, seconds(4));
    ASSERT_NE(image, nullptr);
    live.publish();
    if (h.previewScene != &live) {
        h.preview->setProject(live.project.get());
        h.preview->setTimeline(&live.seq());
        h.preview->setSnapshotPublisher(&live.publisher);
        h.preview->invalidateCacheDirect();
        h.previewScene = &live;
    }
    h.preview->setGpuDisplayMode(true);
    struct Restore { CompositeService* p; ~Restore() { p->setGpuDisplayMode(false); } } restore{h.preview.get()};

    auto display = [&](RenderRequestType type, std::string* why) -> std::shared_ptr<CachedFrame> {
        RenderRequest request;
        request.type = type;
        request.quality = RenderQuality::Auto;
        request.exactness = defaultExactnessFor(type);
        request.timelineTick = seconds(1);
        request.outputWidth = kW;
        request.outputHeight = kH;
        request.stillFrame = type == RenderRequestType::Still;
        request.scrubMode = type == RenderRequestType::Scrub;
        request.preferGpuOutput = h.preview->gpuDisplayMode();
        request.caller = "test_golden_frames display";
        RenderResult result;
        for (int attempt = 0; attempt < 400; ++attempt) {
            result = h.preview->renderFrame(request);
            if (result.frame && result.status != RenderResultStatus::Pending &&
                !result.diagnostics.provisionalSource)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        vkDeviceWaitIdle(GpuContext::get().device().handle());
        const bool hadLazy = result.frame && static_cast<bool>(result.frame->lazyReadback);
        if (!result.frame || !result.frame->ensurePixels()) {
            *why = std::string("display ") + toString(result.status) + ": " +
                   result.diagnostics.warning + " frame=" + (result.frame ? "yes" : "no") +
                   (result.frame ? " gpuReady=" + std::to_string(result.frame->gpuReady) +
                        " lazy=" + std::to_string(hadLazy) +
                        " size=" + std::to_string(result.frame->width) + "x" +
                        std::to_string(result.frame->height) : std::string());
            return nullptr;
        }
        return result.frame;
    };

    // GPU display records a CPU readback only for scrub frames; the
    // composite itself is the same one a paused or playing monitor shows.
    for (auto type : {RenderRequestType::Scrub}) {
        SCOPED_TRACE("scrub");
        auto& clip = *image;
        while (clip.effects().effectCount() > 0)
            (void)clip.effects().removeEffect(0);
        live.publisher.markDirty(SnapshotPublisher::DirtyScope::ActiveSequence);
        live.publisher.publish();
        h.preview->requestCacheInvalidation();

        std::string why;
        auto before = display(type, &why);
        ASSERT_TRUE(before) << why;
        const double lumaBefore = meanLuma(*before);

        auto grading = std::make_unique<ColorGrading>();
        auto* effect = grading.get();
        clip.effects().addEffect(std::move(grading));
        effect->param(ColorGrading::Exposure).track = KeyframeTrack<float>(2.0f);
        live.publisher.markDirty(SnapshotPublisher::DirtyScope::ActiveSequence);
        live.publisher.publish();
        h.preview->requestCacheInvalidation();
        auto after = display(type, &why);
        ASSERT_TRUE(after) << why;
        EXPECT_GT(meanLuma(*after), lumaBefore + 10.0);

        // A second edit to the same, already-added effect.
        effect->param(ColorGrading::Exposure).track = KeyframeTrack<float>(-2.0f);
        live.publisher.markDirty(SnapshotPublisher::DirtyScope::ActiveSequence);
        live.publisher.publish();
        h.preview->requestCacheInvalidation();
        auto darker = display(type, &why);
        ASSERT_TRUE(darker) << why;
        EXPECT_LT(meanLuma(*darker), lumaBefore - 10.0);
    }
}

// Diagnostic, env-gated: ROUNDTABLE_GRADE_PROJECT=<.rtp>. Lists every clip
// carrying Color Grading and renders its middle frame with the grade on and
// off; a grade that changes nothing on screen is reported.
TEST(GoldenFrames, ColorGradingInProjectFromEnvironment)
{
    REQUIRE_GPU();
    const char* projectPath = std::getenv("ROUNDTABLE_GRADE_PROJECT");
    if (!projectPath || !*projectPath) GTEST_SKIP() << "ROUNDTABLE_GRADE_PROJECT not set";
    std::vector<uint8_t> bytes;
    {
        std::FILE* f = std::fopen(projectPath, "rb");
        ASSERT_NE(f, nullptr);
        std::fseek(f, 0, SEEK_END);
        bytes.resize(static_cast<size_t>(std::ftell(f)));
        std::fseek(f, 0, SEEK_SET);
        ASSERT_EQ(std::fread(bytes.data(), 1, bytes.size(), f), bytes.size());
        std::fclose(f);
    }
    ProjectSerializer serializer;
    auto loaded = serializer.deserialize(bytes);
    ASSERT_NE(loaded, nullptr);
    Scene scene(std::move(loaded));
    auto& h = *g_harness;

    ScopedSpineTestLoader spineLoader(*h.preview);

    int checked = 0;
    int compared = 0;
    for (size_t si = 0; si < scene.project->sequenceCount(); ++si) {
        Timeline& seq = *scene.project->sequence(si);
        for (size_t ti = 0; ti < seq.trackCount(); ++ti) {
            Track* track = seq.track(ti);
            for (size_t ci = 0; ci < track->clipCount(); ++ci) {
                Clip* clip = track->clip(ci);
                for (size_t ei = 0; ei < clip->effects().effectCount(); ++ei) {
                    auto& fx = clip->effects().effect(ei);
                    if (fx.effectType() != EffectType::ColorGrading) continue;
                    auto& grade = static_cast<ColorGrading&>(fx);
                    std::string nonDefault;
                    const ColorGrading fresh;
                    for (size_t p = 0; p < grade.paramCount(); ++p) {
                        const float v = grade.param(p).track.evaluate(0);
                        const float d = fresh.param(p).track.evaluate(0);
                        if (std::abs(v - d) > 1e-4f)
                            nonDefault += " p" + std::to_string(p) + "=" + std::to_string(v) +
                                          "(def " + std::to_string(d) + ", keys " +
                                          std::to_string(grade.param(p).track.keyframeCount()) + ")";
                    }
                    std::cout << "[GRADE] seq '" << seq.name() << "' track " << ti
                              << " clip '" << clip->label() << "' "
                              << (dynamic_cast<ImageClip*>(clip) ? "IMAGE" : "other")
                              << " fx#" << ei << "/" << clip->effects().effectCount()
                              << " enabled=" << fx.isEnabled()
                              << " sections b" << grade.basicEnabled() << " c" << grade.creativeEnabled()
                              << " w" << grade.wheelsEnabled() << " k" << grade.curvesEnabled()
                              << " h" << grade.hslEnabled() << " v" << grade.vignetteEnabled()
                              << " |" << nonDefault << "\n";
                    if (!fx.isEnabled() || checked >= 12) continue;
                    ++checked;

                    // Render this sequence at the clip's middle, grade on / off.
                    scene.publisher.bind(scene.project.get(), &seq);
                    h.preview->setProject(scene.project.get());
                    h.preview->setTimeline(&seq);
                    h.preview->setSnapshotPublisher(&scene.publisher);
                    h.previewScene = nullptr;
                    const int64_t tick = clip->timelineIn() + clip->duration() / 2;
                    auto render = [&]() -> std::shared_ptr<CachedFrame> {
                        scene.publisher.markDirty(SnapshotPublisher::DirtyScope::ActiveSequence);
                        scene.publisher.publish();
                        h.preview->invalidateCacheDirect();
                        RenderRequest request;
                        request.type = RenderRequestType::Still;
                        request.quality = RenderQuality::Full;
                        request.exactness = RenderExactness::ExactRequired;
                        request.timelineTick = tick;
                        request.outputWidth = 960;
                        request.outputHeight = 540;
                        request.stillFrame = true;
                        request.caller = "grade diagnostic";
                        RenderResult result;
                        for (int attempt = 0; attempt < 1500; ++attempt) {
                            result = h.preview->renderFrame(request);
                            if (result.status != RenderResultStatus::Pending &&
                                !result.diagnostics.provisionalSource)
                                break;
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        }
                        if (result.status != RenderResultStatus::Ready ||
                            result.diagnostics.provisionalSource || result.diagnostics.heldFrame ||
                            !result.frame || !result.frame->ensurePixels() ||
                            result.frame->pixels.empty()) {
                            ADD_FAILURE() << seq.name() << " / " << clip->label()
                                << " tick " << tick << " grade " << (fx.isEnabled() ? "on" : "off")
                                << " status " << toString(result.status)
                                << " provisional " << result.diagnostics.provisionalSource
                                << " layers " << result.diagnostics.layerCount
                                << " " << result.diagnostics.warning;
                            return nullptr;
                        }
                        return result.frame;
                    };
                    auto on = render();
                    fx.setEnabled(false);
                    auto off = render();
                    fx.setEnabled(true);
                    if (!on || !off) continue;
                    ASSERT_EQ(on->width, off->width);
                    ASSERT_EQ(on->height, off->height);
                    ASSERT_EQ(on->pixels.size(), off->pixels.size());
                    ++compared;
                    double diff = 0.0;
                    for (size_t i = 0; i < on->pixels.size() && i < off->pixels.size(); ++i)
                        diff += std::abs(int(on->pixels[i]) - int(off->pixels[i]));
                    diff /= std::max<size_t>(1, on->pixels.size());
                    std::cout << "   tick " << tick << " mean |on-off| = " << diff
                              << " luma on " << meanLuma(*on) << " off " << meanLuma(*off) << "\n";
                }
            }
        }
    }
    if (!checked) GTEST_SKIP() << "No enabled color grades in this project";
    std::cout << "[GRADE] checked " << compared << "/" << checked << " paired renders\n";
    EXPECT_EQ(compared, checked);
}

TEST(GoldenFrames, AdjustmentClipGradesEverythingBelow)
{
    REQUIRE_GPU();
    Scene scene;
    const auto tracks = scene.videoTracks(3);
    addImage(*tracks[0], g_harness->checker, 0, seconds(4));
    auto* bars = addImage(*tracks[1], g_harness->bars, 0, seconds(4));
    bars->scaleX().writeValue(0, 0.6f);
    bars->scaleY().writeValue(0, 0.6f);
    auto adjustment = std::make_unique<AdjustmentClip>();
    adjustment->setDuration(seconds(4));
    auto tint = createEffect(EffectType::Tint);
    driveParams(*tint);
    adjustment->effects().addEffect(std::move(tint));
    tracks[2]->addClip(std::move(adjustment));
    auto frame = renderBoth(scene, seconds(1));
    ASSERT_TRUE(frame);
    expectGolden(*frame, "adjustment_tint");
    expectRoundTrip(scene, seconds(1), *frame);
    expectNv12MatchesBgra(scene, seconds(1), *frame);
}

TEST(GoldenFrames, ClipAndEffectMasks)
{
    REQUIRE_GPU();
    Scene scene;
    const auto tracks = scene.videoTracks(2);
    addImage(*tracks[0], g_harness->checker, 0, seconds(4));
    auto* top = addImage(*tracks[1], g_harness->bars, 0, seconds(4));
    OpacityMask ellipse;
    ellipse.shape = MaskShape::Ellipse;
    ellipse.base.centerX = 0.4f;
    ellipse.base.width = 0.6f;
    ellipse.base.height = 0.7f;
    ellipse.feather.setDefaultValue(12.0f);
    top->addMask(ellipse);
    auto blur = createEffect(EffectType::Blur);
    driveParams(*blur);
    OpacityMask rect;
    rect.shape = MaskShape::Rectangle;
    rect.base.centerX = 0.7f;
    rect.base.width = 0.3f;
    rect.base.height = 0.4f;
    rect.inverted = true;
    blur->addMask(rect);
    top->effects().addEffect(std::move(blur));
    auto frame = renderBoth(scene, seconds(1));
    ASSERT_TRUE(frame);
    expectGolden(*frame, "masks_clip_ellipse_effect_rect");
    expectRoundTrip(scene, seconds(1), *frame);
    expectNv12MatchesBgra(scene, seconds(1), *frame);
}

TEST(GoldenFrames, NestedFramesKeepTheSameChildAcrossSiblingEdits)
{
    REQUIRE_GPU();
    Scene scene;
    scene.addSequence("B");
    auto& child = scene.addSequence("C");
    auto& neighbor = scene.addSequence("D");
    addImage(*child.addVideoTrack("Child"), g_harness->bars, 0, seconds(4));
    addImage(*neighbor.addVideoTrack("Neighbor"), g_harness->checker, 0, seconds(4));
    auto nested = std::make_unique<SequenceClip>();
    nested->setSequenceIndex(2);
    nested->setDuration(seconds(4));
    auto* link = static_cast<SequenceClip*>(scene.videoTracks(1)[0]->addClip(std::move(nested)));
    ASSERT_TRUE(link);
    ASSERT_TRUE(scene.project->refreshSequenceReferences());
    const auto tick = seconds(1);
    const auto reference = renderBoth(scene, tick);
    ASSERT_TRUE(reference);
    const auto prior = scene.publisher.latest();

    auto sibling = scene.project->extractSequence(1);
    ASSERT_TRUE(sibling);
    ASSERT_TRUE(scene.publisher.isDirty());
    ASSERT_TRUE(scene.publisher.publish());
    const auto current = scene.publisher.latest();
    ASSERT_EQ(link->sequenceIndex(), 1u);
    ASSERT_EQ(prior->resolveNested(*link), prior->sequenceAt(2));
    ASSERT_EQ(current->resolveNested(*link), current->sequenceAt(1));
    scene.exportSnapshot.reset();
    const auto shifted = renderBoth(scene, tick);
    ASSERT_TRUE(shifted);
    EXPECT_TRUE(samePixels(*reference, *shifted));
    expectRoundTrip(scene, tick, *reference);

    ASSERT_TRUE(scene.project->insertSequence(1, std::move(sibling)));
    scene.exportSnapshot.reset();
    const auto restored = renderBoth(scene, tick);
    ASSERT_TRUE(restored);
    EXPECT_TRUE(samePixels(*reference, *restored));
}

TEST(GoldenFrames, NestedSequenceAndCrop)
{
    REQUIRE_GPU();
    Scene scene;
    Timeline& inner = scene.addSequence("Inner");
    auto* innerBars = addImage(*inner.addVideoTrack("Inner V1"), g_harness->bars, 0, seconds(4));
    auto blur = createEffect(EffectType::Blur);
    driveParams(*blur);
    innerBars->effects().addEffect(std::move(blur));

    const auto tracks = scene.videoTracks(3);
    addImage(*tracks[0], g_harness->checker, 0, seconds(4));
    auto nested = std::make_unique<SequenceClip>();
    nested->setSequenceIndex(1);
    nested->setDuration(seconds(4));
    nested->scaleX().writeValue(0, 0.5f);
    nested->scaleY().writeValue(0, 0.5f);
    nested->positionX().writeValue(0, -400.0f);
    nested->rotation().writeValue(0, 10.0f);
    tracks[1]->addClip(std::move(nested));
    auto* cropped = addImage(*tracks[2], g_harness->bars, 0, seconds(4));
    cropped->setCrop(55.0f, 10.0f, 5.0f, 15.0f);   // percent

    auto frame = renderBoth(scene, seconds(1));
    ASSERT_TRUE(frame);
    expectGolden(*frame, "nested_sequence_and_crop");
    expectRoundTrip(scene, seconds(1), *frame);
    expectNv12MatchesBgra(scene, seconds(1), *frame);
}

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ E. Text ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬

TEST(GoldenFrames, TextLayer)
{
    REQUIRE_GPU();
    if (!QFontDatabase::hasFamily(QStringLiteral("Arial")))
        GTEST_SKIP() << "Arial is not installed";
    Scene scene;
    const auto tracks = scene.videoTracks(2);
    addImage(*tracks[0], g_harness->checker, 0, seconds(4));
    auto graphic = std::make_unique<GraphicClip>();
    graphic->setDuration(seconds(4));
    auto* text = graphic->addTextLayer("Golden 123");
    text->setFontFamily("Arial");
    text->setFontSize(32.0f);   // sequence pixels (256 wide)
    text->setFillForAll(true, 0xFFFFD040);
    tracks[1]->addClip(std::move(graphic));
    auto frame = renderBoth(scene, seconds(1));
    ASSERT_TRUE(frame);
    expectGolden(*frame, "text_arial");
    expectRoundTrip(scene, seconds(1), *frame);
}

// ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ F. Paths the render core must keep ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬ÃƒÂ¢Ã¢â‚¬ÂÃ¢â€šÂ¬
// Pins for compositor paths the sections above don't reach: partial and
// stacked adjustment layers, several effected layers in one frame, temporal
// interpolation, one-sided dissolves, legacy-space masks and static reuse.

TEST(GoldenFrames, AdjustmentClipAtPartialStrengthAndStacked)
{
    REQUIRE_GPU();
    auto build = [](Scene& scene, bool stacked) {
        const auto tracks = scene.videoTracks(stacked ? 4 : 3);
        addImage(*tracks[0], g_harness->checker, 0, seconds(4));
        auto* bars = addImage(*tracks[1], g_harness->bars, 0, seconds(4));
        bars->scaleX().writeValue(0, 0.6f);
        bars->scaleY().writeValue(0, 0.6f);
        auto tint = std::make_unique<AdjustmentClip>();
        tint->setDuration(seconds(4));
        auto effect = createEffect(EffectType::Tint);
        driveParams(*effect);
        tint->effects().addEffect(std::move(effect));
        if (!stacked) tint->opacity().writeValue(0, 0.5f);
        tracks[2]->addClip(std::move(tint));
        if (stacked) {
            // Directly on top of the first: its graded frame feeds this one.
            auto blur = std::make_unique<AdjustmentClip>();
            blur->setDuration(seconds(4));
            auto effect2 = createEffect(EffectType::Blur);
            driveParams(*effect2);
            blur->effects().addEffect(std::move(effect2));
            tracks[3]->addClip(std::move(blur));
        }
    };
    {
        SCOPED_TRACE("half strength");
        Scene scene;
        build(scene, false);
        auto frame = renderBoth(scene, seconds(1));
        ASSERT_TRUE(frame);
        expectGolden(*frame, "adjustment_tint_half_strength");
        expectRoundTrip(scene, seconds(1), *frame);
        expectNv12MatchesBgra(scene, seconds(1), *frame);
    }
    {
        SCOPED_TRACE("stacked");
        Scene scene;
        build(scene, true);
        auto frame = renderBoth(scene, seconds(1));
        ASSERT_TRUE(frame);
        expectGolden(*frame, "adjustment_tint_then_blur");
        expectRoundTrip(scene, seconds(1), *frame);
    }
}

// EffectProcessor has one pair of ping-pong images for every layer, so each
// effected layer's result must be copied out before the next one runs.
TEST(GoldenFrames, TwoEffectedClipsAndADissolveBetweenThem)
{
    REQUIRE_GPU();
    {
        SCOPED_TRACE("stacked layers");
        Scene scene;
        const auto tracks = scene.videoTracks(2);
        auto* bottom = addImage(*tracks[0], g_harness->checker, 0, seconds(4));
        auto blur = createEffect(EffectType::Blur);
        driveParams(*blur);
        bottom->effects().addEffect(std::move(blur));
        auto* top = addImage(*tracks[1], g_harness->bars, 0, seconds(4));
        top->scaleX().writeValue(0, 0.5f);
        top->scaleY().writeValue(0, 0.5f);
        auto tint = createEffect(EffectType::Tint);
        driveParams(*tint);
        top->effects().addEffect(std::move(tint));
        auto frame = renderBoth(scene, seconds(1));
        ASSERT_TRUE(frame);
        expectGolden(*frame, "two_effected_layers");
        expectRoundTrip(scene, seconds(1), *frame);
    }
    {
        SCOPED_TRACE("dissolve");
        TransitionScene s;
        const TransitionType type = TransitionType::CrossDissolve;
        buildCut(s, &type);
        auto tint = createEffect(EffectType::Tint);
        driveParams(*tint);
        s.left->effects().addEffect(std::move(tint));
        auto blur = createEffect(EffectType::Blur);
        driveParams(*blur);
        s.right->effects().addEffect(std::move(blur));
        auto frame = renderBoth(s.scene, seconds(2));
        ASSERT_TRUE(frame);
        expectGolden(*frame, "dissolve_between_effected_clips");
        expectNv12MatchesBgra(s.scene, seconds(2), *frame);
    }
}

TEST(GoldenFrames, FrameBlendingOnASlowedClip)
{
    REQUIRE_GPU();
    const std::pair<TimeInterpolation, const char*> modes[] = {
        {TimeInterpolation::FrameBlending, "frame_blending"},
        {TimeInterpolation::OpticalFlow, "optical_flow"},
    };
    for (const auto& [mode, name] : modes) {
        SCOPED_TRACE(name);
        Scene scene;
        auto* v1 = scene.seq().addVideoTrack("V1");
        auto* clip = addIndexedVideo(*v1, 30, 0, frames(80), 10, 0.5);
        clip->setTimeInterpolation(mode);
        // Sequence frame 3 lands halfway between source frames 11 and 12.
        auto frame = renderBoth(scene, frames(3));
        ASSERT_TRUE(frame);
        expectGolden(*frame, std::string(name) + "_half_speed");
        expectRoundTrip(scene, frames(3), *frame);
    }
}

TEST(GoldenFrames, OneSidedCrossDissolvesAtHeadAndTail)
{
    REQUIRE_GPU();
    Scene scene;
    auto* v1 = scene.seq().addVideoTrack("V1");
    auto* clip = addImage(*v1, g_harness->bars, seconds(1), seconds(2));
    Transition in;
    in.type = TransitionType::CrossDissolve;
    in.duration = seconds(0.5);
    in.rightClipId = clip->id();
    in.editPointTick = clip->timelineIn();
    v1->addTransition(in);
    Transition out;
    out.type = TransitionType::CrossDissolve;
    out.duration = seconds(0.5);
    out.leftClipId = clip->id();
    out.editPointTick = clip->timelineOut();
    v1->addTransition(out);

    auto head = renderBoth(scene, clip->timelineIn());
    ASSERT_TRUE(head);
    EXPECT_LT(meanLuma(*head), 8.0) << "the first frame of a dissolve-in is not black";
    auto in25 = renderBoth(scene, clip->timelineIn() + seconds(0.25));
    ASSERT_TRUE(in25);
    expectGolden(*in25, "cross_dissolve_in_middle");
    auto out25 = renderBoth(scene, clip->timelineOut() - seconds(0.25));
    ASSERT_TRUE(out25);
    expectGolden(*out25, "cross_dissolve_out_middle");
    expectRoundTrip(scene, clip->timelineIn() + seconds(0.25), *in25);
}

// Masks from projects older than format v30 are kept in sequence-frame space
// and placed through the clip transform at render time.
TEST(GoldenFrames, LegacySequenceSpaceMask)
{
    REQUIRE_GPU();
    Scene scene;
    const auto tracks = scene.videoTracks(2);
    addImage(*tracks[0], g_harness->checker, 0, seconds(4));
    auto* top = addImage(*tracks[1], g_harness->bars, 0, seconds(4));
    top->scaleX().writeValue(0, 0.7f);
    top->scaleY().writeValue(0, 0.7f);
    top->positionX().writeValue(0, 40.0f);
    OpacityMask legacy;
    legacy.shape = MaskShape::Ellipse;
    legacy.coordinateSpace = MaskCoordinateSpace::LegacySequenceFrame;
    legacy.base.centerX = 0.45f;
    legacy.base.width = 0.5f;
    legacy.base.height = 0.6f;
    top->addMask(legacy);
    // A source-space mask on the same clip is drawn with it.
    OpacityMask local;
    local.shape = MaskShape::Rectangle;
    local.base.centerX = 0.75f;
    local.base.width = 0.2f;
    local.base.height = 0.3f;
    top->addMask(local);
    // No save and load here: loading upgrades legacy masks to source space.
    auto frame = renderBoth(scene, seconds(1));
    ASSERT_TRUE(frame);
    expectGolden(*frame, "mask_legacy_and_source_space");
}

// An unchanged stack of still sources is composited once and reused until
// the layer state changes or the cache is invalidated.
TEST(GoldenFrames, StaticFramesAreReusedUntilAnEdit)
{
    REQUIRE_GPU();
    Scene scene;
    const auto tracks = scene.videoTracks(2);
    addImage(*tracks[0], g_harness->checker, 0, seconds(4));
    auto* top = addImage(*tracks[1], g_harness->bars, 0, seconds(4));
    top->scaleX().writeValue(0, 0.5f);
    top->scaleY().writeValue(0, 0.5f);
    scene.publish();

    std::string why;
    auto first = renderPreview(scene, seconds(1), &why);
    ASSERT_TRUE(first) << why;
    auto again = renderPreview(scene, seconds(1), &why);
    ASSERT_TRUE(again) << why;
    EXPECT_EQ(again.get(), first.get()) << "an unchanged still frame was composited again";
    auto later = renderPreview(scene, seconds(2), &why);
    ASSERT_TRUE(later) << why;
    EXPECT_EQ(later.get(), first.get())
        << "the same still picture at another tick was composited again";

    top->opacity().writeValue(0, 0.5f);
    scene.publish();
    auto edited = renderPreview(scene, seconds(1), &why);
    ASSERT_TRUE(edited) << why;
    EXPECT_NE(edited.get(), first.get()) << "an edit reused the old composite";
    EXPECT_FALSE(samePixels(*edited, *first));

    g_harness->preview->requestCacheInvalidation();
    auto refreshed = renderPreview(scene, seconds(1), &why);
    ASSERT_TRUE(refreshed) << why;
    EXPECT_NE(refreshed.get(), edited.get()) << "an invalidation kept the old composite";
    EXPECT_TRUE(samePixels(*refreshed, *edited));
}

// The timeline's render bar asks, frame by frame, whether "Render In to Out"
// has stored a frame for the current settings: yes exactly over the rendered
// range, and no again once an edit changes what the frame would show.
TEST(GoldenFrames, RenderBarSeesExactlyThePreRenderedFrames)
{
    REQUIRE_GPU();
    Scene scene;
    const auto tracks = scene.videoTracks(1);
    auto* clip = addImage(*tracks[0], g_harness->bars, 0, seconds(4));
    scene.publish();
    std::string why;
    ASSERT_TRUE(renderPreview(scene, 0, &why)) << why;   // binds the preview to the scene

    auto& preview = *g_harness->preview;
    const int64_t inside = seconds(1) + frames(3);
    EXPECT_FALSE(preview.isTickCached(inside));
    ASSERT_GT(preview.renderRangeToCache(seconds(1), seconds(2), kW, kH, {}, {},
                                         /*forceFullResolution=*/true), 0);
    EXPECT_TRUE(preview.isTickCached(seconds(1)));
    EXPECT_TRUE(preview.isTickCached(inside));
    EXPECT_FALSE(preview.isTickCached(seconds(3)));   // never rendered

    clip->opacity().writeValue(0, 0.5f);
    scene.publish();
    EXPECT_FALSE(preview.isTickCached(inside)) << "an edited frame still read as pre-rendered";
}
