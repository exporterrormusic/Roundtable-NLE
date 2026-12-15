/*
 * test_export.cpp — Unit tests for the Export Pipeline (Step 24).
 *
 * Tests: Encoder enums/config/factory, ExportPresets, ContainerFormats,
 *        AudioMixdown, RenderQueue job management.
 */

#include <gtest/gtest.h>

#include "Encoder.h"
#include "AudioMixdown.h"
#include "Muxer.h"
#include "RenderQueue.h"
#include "ExportIntegrity.h"

#include "cache/FrameCache.h"
#include "project/Project.h"
#include "project/ProjectSerializer.h"
#include <cstdlib>
#include <iostream>
#include "playback/SnapshotPublisher.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/AudioClip.h"
#include "timeline/CaptionClip.h"
#include "PacketDemuxer.h"
#include "timeline/VideoClip.h"
#include "Constants.h"
#include "FrameTime.h"
#include "audiofx/ParametricEQ.h"
#include "audiofx/FxChain.h"
#include "audio/AudioFile.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <thread>

#ifdef ROUNDTABLE_HAS_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
}
#endif

using namespace rt;

// ═════════════════════════════════════════════════════════════════════════════
// Encoder enums and config
// ═════════════════════════════════════════════════════════════════════════════

TEST(ExportEncoder, CodecNames)
{
    EXPECT_STREQ(encoderCodecName(EncoderCodec::H264), "H.264");
    EXPECT_STREQ(encoderCodecName(EncoderCodec::H265), "H.265");
    EXPECT_STREQ(encoderCodecName(EncoderCodec::AV1), "AV1");
    EXPECT_STREQ(encoderCodecName(EncoderCodec::ProRes), "ProRes");
    EXPECT_STREQ(encoderCodecName(EncoderCodec::DNxHR), "DNxHR");
    EXPECT_STREQ(encoderCodecName(EncoderCodec::ImageSequence), "Image Sequence");
}

TEST(ExportEncoder, CodecCount)
{
    EXPECT_EQ(static_cast<int>(EncoderCodec::Count), 6);
}

TEST(ExportEncoder, ConfigDefaults)
{
    EncoderConfig cfg;
    EXPECT_EQ(cfg.width, 1920u);
    EXPECT_EQ(cfg.height, 1080u);
    EXPECT_DOUBLE_EQ(cfg.fps, 30.0);
    EXPECT_EQ(cfg.fpsNum, 30);
    EXPECT_EQ(cfg.fpsDen, 1);
    EXPECT_EQ(cfg.codec, EncoderCodec::H264);
    EXPECT_EQ(cfg.preset, EncoderPreset::Medium);
    EXPECT_EQ(cfg.hwAccel, HardwareAccel::None);
    EXPECT_EQ(cfg.crf, 23);
    EXPECT_EQ(cfg.bitrateMbps, 0);
    EXPECT_EQ(cfg.gopSize, 0);
    EXPECT_TRUE(cfg.bt709);
}

TEST(ExportEncoder, PresetEnum)
{
    EXPECT_EQ(static_cast<int>(EncoderPreset::Ultrafast), 0);
    EXPECT_EQ(static_cast<int>(EncoderPreset::Veryslow), 8);
    EXPECT_EQ(static_cast<int>(EncoderPreset::Count), 9);
}

TEST(ExportEncoder, HardwareAccelEnum)
{
    EXPECT_EQ(static_cast<int>(HardwareAccel::None), 0);
    EXPECT_EQ(static_cast<int>(HardwareAccel::NVENC), 1);
    EXPECT_EQ(static_cast<int>(HardwareAccel::QSV), 2);
    EXPECT_EQ(static_cast<int>(HardwareAccel::AMF), 3);
    EXPECT_EQ(static_cast<int>(HardwareAccel::Count), 4);
}

TEST(ExportEncoder, ProResProfileEnum)
{
    EXPECT_EQ(static_cast<int>(ProResProfile::Proxy), 0);
    EXPECT_EQ(static_cast<int>(ProResProfile::HQ), 3);
    EXPECT_EQ(static_cast<int>(ProResProfile::_4444), 4);
    EXPECT_EQ(static_cast<int>(ProResProfile::Count), 6);
}

TEST(ExportEncoder, ImageFormatEnum)
{
    EXPECT_EQ(static_cast<int>(ImageFormat::PNG), 0);
    EXPECT_EQ(static_cast<int>(ImageFormat::JPEG), 2);
    EXPECT_EQ(static_cast<int>(ImageFormat::Count), 3);
}

TEST(ExportEncoder, EncodedPacketDefaults)
{
    EncodedPacket pkt;
    EXPECT_EQ(pkt.data, nullptr);
    EXPECT_EQ(pkt.size, 0);
    EXPECT_EQ(pkt.pts, 0);
    EXPECT_EQ(pkt.dts, 0);
    EXPECT_FALSE(pkt.isKeyframe);
    EXPECT_FALSE(pkt.ownsData);
}

TEST(ExportEncoder, FactoryCreatesEncoder)
{
    // Factory should create encoders (they may fail to init without FFmpeg,
    // but the factory itself should return a non-null pointer)
    auto h264 = Encoder::create(EncoderCodec::H264, HardwareAccel::None);
    EXPECT_NE(h264, nullptr);

    auto h265 = Encoder::create(EncoderCodec::H265, HardwareAccel::None);
    EXPECT_NE(h265, nullptr);

    auto av1 = Encoder::create(EncoderCodec::AV1, HardwareAccel::None);
    EXPECT_NE(av1, nullptr);

    auto prores = Encoder::create(EncoderCodec::ProRes, HardwareAccel::None);
    EXPECT_NE(prores, nullptr);

    auto imgseq = Encoder::create(EncoderCodec::ImageSequence, HardwareAccel::None);
    EXPECT_NE(imgseq, nullptr);
}

TEST(ExportEncoder, FactoryInvalidCodec)
{
    auto enc = Encoder::create(EncoderCodec::Count, HardwareAccel::None);
    EXPECT_EQ(enc, nullptr);
}

#ifdef ROUNDTABLE_HAS_FFMPEG
// Real CPU encode: opens the FFmpeg encoder and pushes a few solid-colour BGRA
// frames through.  Verifies the prores_aw (non-4444) / prores_ks (4444) split
// actually opens and produces packets in this FFmpeg build — the thing the
// factory-only tests above can't catch.  No GPU needed (pure libavcodec).
namespace {
bool encodeSolidProRes(ProResProfile profile, int frames)
{
    EncoderConfig cfg;
    cfg.width  = 128;
    cfg.height = 128;
    cfg.fpsNum = 30;
    cfg.fpsDen = 1;
    cfg.codec  = EncoderCodec::ProRes;
    cfg.proresProfile = profile;

    auto enc = Encoder::create(EncoderCodec::ProRes, HardwareAccel::None);
    if (!enc || !enc->init(cfg)) return false;
    if (!enc->is10BitTarget()) return false;   // ProRes is always 10-bit here

    std::vector<uint8_t> bgra(static_cast<size_t>(cfg.width) * cfg.height * 4, 160);
    for (int i = 0; i < frames; ++i)
        enc->encodeFrame(bgra.data(), i);
    enc->flush();
    const bool produced = enc->framesEncoded() > 0;
    enc->shutdown();
    return produced;
}
} // namespace

TEST(ExportEncoder, ProResNon4444EncodesViaAw)
{
    // Proxy/LT/Standard/HQ route to prores_aw (or fall back to prores_ks).
    EXPECT_TRUE(encodeSolidProRes(ProResProfile::HQ, 4));
}

TEST(ExportEncoder, ProRes4444EncodesViaKs)
{
    // 4444 / 4444 XQ need prores_ks (alpha / 4:4:4).
    EXPECT_TRUE(encodeSolidProRes(ProResProfile::_4444, 4));
}

namespace {

struct Yuv { int y, cb, cr; };

/// A decoded YUV420P picture.
struct Picture
{
    int width{0}, height{0};
    std::vector<uint8_t> y, u, v;   // tight planes
    Yuv at(int x, int yy) const
    {
        return {y[yy * width + x], u[(yy / 2) * (width / 2) + x / 2],
                v[(yy / 2) * (width / 2) + x / 2]};
    }
};

/// Encode `frames` frames with the CPU H.264 encoder, submitting each through
/// `submit`, decode the stream and return its last picture.
bool encodeH264AndDecode(int width, int height, int frames,
                         const std::function<void(Encoder&, int)>& submit,
                         Picture& out, HardwareAccel accel = HardwareAccel::None,
                         bool* hardware = nullptr)
{
    EncoderConfig cfg;
    cfg.width   = static_cast<uint32_t>(width);
    cfg.height  = static_cast<uint32_t>(height);
    cfg.fpsNum  = 30;
    cfg.fpsDen  = 1;
    cfg.codec   = EncoderCodec::H264;
    cfg.hwAccel = accel;
    cfg.crf     = 10;

    auto enc = Encoder::create(EncoderCodec::H264, accel);
    if (!enc || !enc->init(cfg)) return false;
    if (hardware) *hardware = enc->isHardwareAccelerated();

    std::vector<std::vector<uint8_t>> packets;
    auto keep = [&](const EncodedPacket& p) {
        if (p.data && p.size > 0) packets.emplace_back(p.data, p.data + p.size);
    };
    for (int i = 0; i < frames; ++i) {
        const int64_t before = enc->framesEncoded();
        submit(*enc, i);
        if (enc->hasFatalError()) return false;
        if (enc->framesEncoded() > before) keep(enc->lastPacket());
        for (const auto& p : enc->pendingPackets()) keep(p);
    }
    enc->flush();
    for (const auto& p : enc->flushedPackets()) keep(p);

    const AVCodec* dec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVCodecContext* dctx = dec ? avcodec_alloc_context3(dec) : nullptr;
    const AVCodecContext* ectx = enc->avCodecContext();
    bool ok = dctx && ectx;
    if (ok && ectx->extradata_size > 0) {
        dctx->extradata = static_cast<uint8_t*>(
            av_mallocz(ectx->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE));
        std::memcpy(dctx->extradata, ectx->extradata, ectx->extradata_size);
        dctx->extradata_size = ectx->extradata_size;
    }
    ok = ok && avcodec_open2(dctx, dec, nullptr) >= 0;
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    bool got = false;
    auto drain = [&] {
        while (avcodec_receive_frame(dctx, frame) == 0) {
            out.width = frame->width;
            out.height = frame->height;
            auto copyPlane = [&](int plane, int w, int h, std::vector<uint8_t>& dst) {
                dst.resize(static_cast<size_t>(w) * h);
                for (int r = 0; r < h; ++r)
                    std::memcpy(dst.data() + static_cast<size_t>(r) * w,
                                frame->data[plane] + r * frame->linesize[plane], w);
            };
            copyPlane(0, frame->width, frame->height, out.y);
            copyPlane(1, frame->width / 2, frame->height / 2, out.u);
            copyPlane(2, frame->width / 2, frame->height / 2, out.v);
            got = true;
        }
    };
    for (auto& data : packets) {
        if (!ok) break;
        av_new_packet(pkt, static_cast<int>(data.size()));
        std::memcpy(pkt->data, data.data(), data.size());
        avcodec_send_packet(dctx, pkt);
        av_packet_unref(pkt);
        drain();
    }
    if (ok) { avcodec_send_packet(dctx, nullptr); drain(); }
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dctx);
    enc->shutdown();
    return ok && got;
}

std::vector<uint8_t> solidBgra(int w, int h, uint8_t b, uint8_t g, uint8_t r)
{
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0; i < bgra.size(); i += 4) {
        bgra[i] = b; bgra[i + 1] = g; bgra[i + 2] = r; bgra[i + 3] = 255;
    }
    return bgra;
}

/// Encode a solid BGRA colour and return the decoded centre pixel.
bool encodeSolidH264(uint8_t b, uint8_t g, uint8_t r, Yuv& out)
{
    const auto bgra = solidBgra(64, 64, b, g, r);
    Picture pic;
    if (!encodeH264AndDecode(64, 64, 3,
                             [&](Encoder& enc, int i) { enc.encodeFrame(bgra.data(), i); },
                             pic))
        return false;
    out = pic.at(32, 32);
    return true;
}

} // namespace

TEST(ExportEncoder, BgraFramesEncodeAsBt709LimitedRange)
{
    // The stream is tagged BT.709, so the BGRA → YUV conversion must use the
    // BT.709 matrix. BT.601 (swscale's default) puts red at Y≈82, not ≈63.
    struct Case { const char* name; uint8_t b, g, r; Yuv want; };
    const Case cases[] = {
        {"red",   0,   0,   255, {63,  102, 240}},
        {"green", 0,   255, 0,   {173, 42,  26}},
        {"blue",  255, 0,   0,   {32,  240, 118}},
        {"grey",  128, 128, 128, {126, 128, 128}},
    };
    for (const auto& c : cases) {
        Yuv got{};
        ASSERT_TRUE(encodeSolidH264(c.b, c.g, c.r, got)) << c.name;
        EXPECT_NEAR(got.y,  c.want.y,  2) << c.name << " Y";
        EXPECT_NEAR(got.cb, c.want.cb, 2) << c.name << " Cb";
        EXPECT_NEAR(got.cr, c.want.cr, 2) << c.name << " Cr";
    }
}

TEST(ExportEncoder, Nv12FramesEncodeTheirOwnPlanes)
{
    // encodeFrameNv12 hands the planes to the encoder as they are: the
    // decoded picture matches the NV12 input up to compression noise (a
    // wrong row pitch or Cb/Cr de-interleave would be off by tens).
    constexpr int w = 96, h = 64, stride = 100;   // padded rows, as the GPU writes
    std::vector<uint8_t> nv12(static_cast<size_t>(stride) * h * 3 / 2, 0);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            nv12[y * stride + x] = static_cast<uint8_t>(16 + 219 * x / (w - 1));
    for (int y = 0; y < h / 2; ++y)
        for (int x = 0; x < w / 2; ++x) {
            nv12[stride * h + y * stride + 2 * x]     = static_cast<uint8_t>(16 + 224 * y / (h / 2 - 1));
            nv12[stride * h + y * stride + 2 * x + 1] = static_cast<uint8_t>(240 - 224 * x / (w / 2 - 1));
        }

    Picture pic;
    ASSERT_TRUE(encodeH264AndDecode(w, h, 3,
        [&](Encoder& enc, int i) {
            ASSERT_TRUE(enc.acceptsNv12());
            enc.encodeFrameNv12(nv12.data(), stride, nv12.data() + stride * h, stride, i);
        }, pic));
    double sumY = 0, sumC = 0;
    int peak = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int d = std::abs(pic.y[y * w + x] - nv12[y * stride + x]);
            sumY += d;
            peak = std::max(peak, d);
        }
    for (int y = 0; y < h / 2; ++y)
        for (int x = 0; x < w / 2; ++x) {
            const int du = std::abs(pic.u[y * (w / 2) + x] - nv12[stride * h + y * stride + 2 * x]);
            const int dv = std::abs(pic.v[y * (w / 2) + x] - nv12[stride * h + y * stride + 2 * x + 1]);
            sumC += du + dv;
            peak = std::max({peak, du, dv});
        }
    EXPECT_LT(sumY / (w * h), 1.0);
    EXPECT_LT(sumC / (w * h / 2), 1.0);
    EXPECT_LE(peak, 6);
}

TEST(ExportEncoder, Nv12SolidColoursDecodeExactly)
{
    // BT.709 red as NV12 (Y=63, Cb=102, Cr=240) decodes to the same values.
    constexpr int w = 64, h = 64;
    std::vector<uint8_t> nv12(static_cast<size_t>(w) * h * 3 / 2, 63);
    for (size_t i = static_cast<size_t>(w) * h; i < nv12.size(); i += 2) {
        nv12[i] = 102;
        nv12[i + 1] = 240;
    }
    Picture pic;
    ASSERT_TRUE(encodeH264AndDecode(w, h, 3,
        [&](Encoder& enc, int i) {
            enc.encodeFrameNv12(nv12.data(), w, nv12.data() + w * h, w, i);
        }, pic));
    const Yuv c = pic.at(32, 32);
    EXPECT_NEAR(c.y, 63, 1);
    EXPECT_NEAR(c.cb, 102, 1);
    EXPECT_NEAR(c.cr, 240, 1);
}

TEST(ExportEncoder, Nv12FramesThroughNvencDecodeExactly)
{
    // NVENC uploads NV12 straight from the caller's planes (padded rows):
    // BT.709 red comes back as it went in.
    constexpr int w = 256, h = 128, stride = 260;
    std::vector<uint8_t> nv12(static_cast<size_t>(stride) * h * 3 / 2, 63);
    for (int y = 0; y < h / 2; ++y)
        for (int x = 0; x < w / 2; ++x) {
            nv12[stride * h + y * stride + 2 * x] = 102;
            nv12[stride * h + y * stride + 2 * x + 1] = 240;
        }
    Picture pic;
    bool hardware = false;
    const bool ok = encodeH264AndDecode(w, h, 3,
        [&](Encoder& enc, int i) {
            enc.encodeFrameNv12(nv12.data(), stride, nv12.data() + stride * h, stride, i);
        }, pic, HardwareAccel::NVENC, &hardware);
    if (!hardware) GTEST_SKIP() << "NVENC unavailable";
    ASSERT_TRUE(ok);
    const Yuv c = pic.at(w / 2, h / 2);
    EXPECT_NEAR(c.y, 63, 1);
    EXPECT_NEAR(c.cb, 102, 1);
    EXPECT_NEAR(c.cr, 240, 1);
}

TEST(ExportEncoder, FractionalFpsAutoGopIsTwoSecondsInFrames)
{
    EncoderConfig cfg;
    cfg.width   = 128;
    cfg.height  = 128;
    cfg.fps     = 60000.0 / 1001.0;
    cfg.fpsNum  = 60000;
    cfg.fpsDen  = 1001;
    cfg.codec   = EncoderCodec::H264;
    cfg.hwAccel = HardwareAccel::None;
    cfg.gopSize = 0;

    auto enc = Encoder::create(EncoderCodec::H264, HardwareAccel::None);
    ASSERT_NE(enc, nullptr);
    ASSERT_TRUE(enc->init(cfg)) << enc->lastError();
    ASSERT_NE(enc->avCodecContext(), nullptr);
    EXPECT_EQ(enc->avCodecContext()->gop_size, 120);
    enc->shutdown();
}
#endif // ROUNDTABLE_HAS_FFMPEG

// ═════════════════════════════════════════════════════════════════════════════
// Container format
// ═════════════════════════════════════════════════════════════════════════════

TEST(ExportMuxer, ContainerFormatNames)
{
    EXPECT_STREQ(containerFormatName(ContainerFormat::MP4), "MP4");
    EXPECT_STREQ(containerFormatName(ContainerFormat::MOV), "MOV");
    EXPECT_STREQ(containerFormatName(ContainerFormat::MKV), "MKV");
    EXPECT_STREQ(containerFormatName(ContainerFormat::WebM), "WebM");
    EXPECT_STREQ(containerFormatName(ContainerFormat::AVI), "AVI");
}

TEST(ExportMuxer, ContainerFormatExtensions)
{
    EXPECT_STREQ(containerFormatExtension(ContainerFormat::MP4), ".mp4");
    EXPECT_STREQ(containerFormatExtension(ContainerFormat::MOV), ".mov");
    EXPECT_STREQ(containerFormatExtension(ContainerFormat::MKV), ".mkv");
    EXPECT_STREQ(containerFormatExtension(ContainerFormat::WebM), ".webm");
    EXPECT_STREQ(containerFormatExtension(ContainerFormat::AVI), ".avi");
}

TEST(ExportMuxer, ContainerFormatCount)
{
    EXPECT_EQ(static_cast<int>(ContainerFormat::Count), 5);
}

TEST(ExportMuxer, MuxerConfigDefaults)
{
    MuxerConfig cfg;
    EXPECT_EQ(cfg.format, ContainerFormat::MP4);
    EXPECT_EQ(cfg.videoWidth, 1920u);
    EXPECT_EQ(cfg.videoHeight, 1080u);
    EXPECT_EQ(cfg.videoFpsNum, 30);
    EXPECT_EQ(cfg.videoFpsDen, 1);
    EXPECT_EQ(cfg.audioSampleRate, 48000u);
    EXPECT_EQ(cfg.audioChannels, 2);
    EXPECT_TRUE(cfg.hasAudio);
}

TEST(ExportMuxer, MuxerNotOpenByDefault)
{
    Muxer muxer;
    EXPECT_FALSE(muxer.isOpen());
    EXPECT_EQ(muxer.videoPtsWritten(), 0);
    EXPECT_EQ(muxer.audioPtsWritten(), 0);
}

// ═════════════════════════════════════════════════════════════════════════════
// Export presets
// ═════════════════════════════════════════════════════════════════════════════

TEST(ExportPresets, PresetNames)
{
    EXPECT_STREQ(exportPresetName(ExportPreset::YouTube1080p30), "YouTube 1080p 30fps");
    EXPECT_STREQ(exportPresetName(ExportPreset::YouTube4K60), "YouTube 4K 60fps");
    EXPECT_STREQ(exportPresetName(ExportPreset::ArchiveProRes), "Archive ProRes HQ");
    EXPECT_STREQ(exportPresetName(ExportPreset::WebOptimized), "Web Optimized");
    EXPECT_STREQ(exportPresetName(ExportPreset::Custom), "Custom");
}

TEST(ExportPresets, PresetCount)
{
    EXPECT_EQ(static_cast<int>(ExportPreset::Count), 9);
}

TEST(ExportPresets, ApplyYouTube1080p30)
{
    ExportJobConfig cfg;
    cfg.applyPreset(ExportPreset::YouTube1080p30);

    EXPECT_EQ(cfg.outputWidth, 1920u);
    EXPECT_EQ(cfg.outputHeight, 1080u);
    EXPECT_EQ(cfg.encoderConfig.codec, EncoderCodec::H264);
    EXPECT_EQ(cfg.encoderConfig.fpsNum, 30);
    EXPECT_EQ(cfg.encoderConfig.crf, 18);
    EXPECT_EQ(cfg.encoderConfig.hwAccel, HardwareAccel::NVENC);
    EXPECT_EQ(cfg.containerFormat, static_cast<uint8_t>(ContainerFormat::MP4));
}

TEST(ExportPresets, ApplyYouTube4K60)
{
    ExportJobConfig cfg;
    cfg.applyPreset(ExportPreset::YouTube4K60);

    EXPECT_EQ(cfg.outputWidth, 3840u);
    EXPECT_EQ(cfg.outputHeight, 2160u);
    EXPECT_EQ(cfg.encoderConfig.codec, EncoderCodec::AV1);
    EXPECT_EQ(cfg.encoderConfig.fpsNum, 60);
    EXPECT_EQ(cfg.encoderConfig.hwAccel, HardwareAccel::NVENC);
}

TEST(ExportPresets, ApplyArchiveProRes)
{
    ExportJobConfig cfg;
    cfg.applyPreset(ExportPreset::ArchiveProRes);

    EXPECT_EQ(cfg.encoderConfig.codec, EncoderCodec::ProRes);
    EXPECT_EQ(cfg.encoderConfig.proresProfile, ProResProfile::HQ);
    EXPECT_EQ(cfg.containerFormat, static_cast<uint8_t>(ContainerFormat::MOV));
}

TEST(ExportPresets, ApplyWebOptimized)
{
    ExportJobConfig cfg;
    cfg.applyPreset(ExportPreset::WebOptimized);

    EXPECT_EQ(cfg.outputWidth, 1280u);
    EXPECT_EQ(cfg.outputHeight, 720u);
    EXPECT_EQ(cfg.encoderConfig.codec, EncoderCodec::H264);
    EXPECT_EQ(cfg.encoderConfig.crf, 23);
}

TEST(ExportPresets, ApplyCustomNoOp)
{
    ExportJobConfig cfg;
    cfg.outputWidth = 999;
    cfg.applyPreset(ExportPreset::Custom);
    // Custom should not change anything
    EXPECT_EQ(cfg.outputWidth, 999u);
}

// ═════════════════════════════════════════════════════════════════════════════
// ExportJobConfig
// ═════════════════════════════════════════════════════════════════════════════

TEST(ExportJobConfig, Defaults)
{
    ExportJobConfig cfg;
    EXPECT_TRUE(cfg.outputPath.empty());
    EXPECT_EQ(cfg.preset, ExportPreset::Custom);
    EXPECT_EQ(cfg.outputWidth, 1920u);
    EXPECT_EQ(cfg.outputHeight, 1080u);
    EXPECT_TRUE(cfg.includeAudio);
    EXPECT_FALSE(cfg.audioOnly);
    EXPECT_EQ(cfg.startFrame, 0);
    EXPECT_EQ(cfg.endFrame, 0);
}

TEST(ExportJobConfig, OutputPathAssignment)
{
    ExportJobConfig cfg;
    cfg.outputPath = "C:/renders/test.mp4";
    EXPECT_EQ(cfg.outputPath.string(), "C:/renders/test.mp4");
}

// ═════════════════════════════════════════════════════════════════════════════
// JobStatus / JobProgress
// ═════════════════════════════════════════════════════════════════════════════

TEST(ExportJob, StatusEnum)
{
    EXPECT_EQ(static_cast<int>(JobStatus::Queued), 0);
    EXPECT_EQ(static_cast<int>(JobStatus::Running), 1);
    EXPECT_EQ(static_cast<int>(JobStatus::Completed), 2);
    EXPECT_EQ(static_cast<int>(JobStatus::Failed), 3);
    EXPECT_EQ(static_cast<int>(JobStatus::Cancelled), 4);
}

TEST(ExportJob, ProgressDefaults)
{
    JobProgress prog;
    EXPECT_EQ(prog.currentFrame.load(), 0);
    EXPECT_EQ(prog.totalFrames.load(), 0);
    EXPECT_FLOAT_EQ(prog.percent.load(), 0.0f);
    EXPECT_DOUBLE_EQ(prog.elapsedSeconds.load(), 0.0);
    EXPECT_DOUBLE_EQ(prog.fps.load(), 0.0);
    EXPECT_TRUE(prog.statusText.empty());
}

TEST(ExportJob, Defaults)
{
    ExportJob job;
    EXPECT_EQ(job.id, 0u);
    EXPECT_EQ(job.status.load(), JobStatus::Queued);
    EXPECT_TRUE(job.error.empty());
}

// ═════════════════════════════════════════════════════════════════════════════
// AudioMixdown
// ═════════════════════════════════════════════════════════════════════════════

TEST(ExportAudioMixdown, ConfigDefaults)
{
    AudioMixdownConfig cfg;
    EXPECT_EQ(cfg.sampleRate, 48000u);
    EXPECT_EQ(cfg.channels, 2u);
    EXPECT_EQ(cfg.codec, AudioCodec::PCM_S16LE);
    EXPECT_FLOAT_EQ(cfg.masterVolume, 1.0f);
}

TEST(ExportAudioMixdown, CodecEnum)
{
    EXPECT_EQ(static_cast<int>(AudioCodec::PCM_S16LE), 0);
    EXPECT_EQ(static_cast<int>(AudioCodec::PCM_F32LE), 1);
    EXPECT_EQ(static_cast<int>(AudioCodec::AAC), 2);
    EXPECT_EQ(static_cast<int>(AudioCodec::FLAC), 3);
    EXPECT_EQ(static_cast<int>(AudioCodec::MP3), 4);
}

TEST(ExportAudioMixdown, CodecExtensions)
{
    EXPECT_STREQ(audioCodecExtension(AudioCodec::PCM_S16LE), ".wav");
    EXPECT_STREQ(audioCodecExtension(AudioCodec::MP3),       ".mp3");
    EXPECT_STREQ(audioCodecExtension(AudioCodec::AAC),       ".m4a");
    EXPECT_STREQ(audioCodecExtension(AudioCodec::FLAC),      ".flac");
}

TEST(ExportAudioMixdown, MixEmptyTimeline)
{
    AudioMixdown mixdown;
    Timeline timeline;

    AudioMixdownConfig cfg;
    cfg.sampleRate = 44100;
    cfg.channels = 2;
    cfg.endTime = 1.0; // 1 second

    auto result = mixdown.mix(timeline, cfg);

    // With no clips, should produce silence
    EXPECT_GE(result.totalFrames, 0);
}

TEST(ExportAudioMixdown, MixdownResultDefaults)
{
    MixdownResult result;
    EXPECT_TRUE(result.samples.empty());
    EXPECT_EQ(result.totalFrames, 0);
    EXPECT_DOUBLE_EQ(result.duration, 0.0);
    EXPECT_EQ(result.sampleRate, 0u);
    EXPECT_EQ(result.channels, 0u);
}

TEST(ExportAudioMixdown, EstimateFileSize)
{
    // PCM 16-bit stereo @ 48kHz for 60 seconds
    AudioMixdownConfig estCfg;
    estCfg.codec = AudioCodec::PCM_S16LE;
    estCfg.sampleRate = 48000;
    estCfg.channels = 2;
    auto size = AudioMixdown::estimateFileSize(estCfg, 60.0);
    // 48000 samples * 2 channels * 2 bytes * 60 sec = 11520000 bytes + WAV header
    EXPECT_GT(size, 11000000u);
    EXPECT_LT(size, 12000000u);
}

TEST(ExportAudioMixdown, EstimateFileSizeAAC)
{
    AudioMixdownConfig estCfg;
    estCfg.codec = AudioCodec::AAC;
    estCfg.sampleRate = 48000;
    estCfg.channels = 2;
    estCfg.bitrate = 192000;
    auto size = AudioMixdown::estimateFileSize(estCfg, 60.0);
    // ~192kbps * 60s / 8 = ~1,440,000 bytes
    EXPECT_GT(size, 1000000u);
    EXPECT_LT(size, 2000000u);
}

TEST(ExportAudioMixdown, WriteWavFile)
{
    // Create a MixdownResult with silence
    MixdownResult mixResult;
    mixResult.samples.resize(48000 * 2, 0.0f); // 1 sec stereo silence
    mixResult.totalFrames = 48000;
    mixResult.duration = 1.0;
    mixResult.sampleRate = 48000;
    mixResult.channels = 2;
    auto tempPath = std::filesystem::temp_directory_path() / "test_export_mix.wav";

    bool ok = AudioMixdown::writeWav(mixResult, tempPath);
    EXPECT_TRUE(ok);

    // Verify file exists and has reasonable size
    EXPECT_TRUE(std::filesystem::exists(tempPath));
    auto fileSize = std::filesystem::file_size(tempPath);
    // WAV header (44 bytes) + 48000 * 2ch * 2 bytes = 192044
    EXPECT_GT(fileSize, 190000u);
    EXPECT_LT(fileSize, 195000u);

    std::filesystem::remove(tempPath);
}

TEST(ExportAudioMixdown, EstimateFileSizeMP3)
{
    AudioMixdownConfig estCfg;
    estCfg.codec = AudioCodec::MP3;
    estCfg.sampleRate = 48000;
    estCfg.channels = 2;
    estCfg.bitrate = 192000;
    auto size = AudioMixdown::estimateFileSize(estCfg, 60.0);
    // ~192kbps * 60s / 8 = ~1,440,000 bytes (same model as AAC)
    EXPECT_GT(size, 1000000u);
    EXPECT_LT(size, 2000000u);
}

// writeAudioFile encodes + muxes via FFmpeg.  Bundled FFmpeg ships libmp3lame,
// the native AAC encoder, and FLAC; if a stripped build lacks one the test
// skips rather than failing.
namespace {
void expectEncodedAudioFile(AudioCodec codec, const char* ext)
{
    MixdownResult mix;
    mix.samples.resize(48000 * 2, 0.0f);  // 1s of stereo silence
    mix.totalFrames = 48000;
    mix.duration    = 1.0;
    mix.sampleRate  = 48000;
    mix.channels    = 2;

    auto path = std::filesystem::temp_directory_path() /
                (std::string("test_export_audioonly") + ext);
    std::filesystem::remove(path);

    bool ok = AudioMixdown::writeAudioFile(mix, path, codec, 192000);
    if (!ok) {
        GTEST_SKIP() << "encoder for " << ext << " unavailable in this FFmpeg build";
    }
    EXPECT_TRUE(std::filesystem::exists(path));
    EXPECT_GT(std::filesystem::file_size(path), 0u);
    std::filesystem::remove(path);
}
} // namespace

TEST(ExportAudioMixdown, WriteMp3File)  { expectEncodedAudioFile(AudioCodec::MP3,  ".mp3"); }
TEST(ExportAudioMixdown, WriteAacFile)  { expectEncodedAudioFile(AudioCodec::AAC,  ".m4a"); }
TEST(ExportAudioMixdown, WriteFlacFile) { expectEncodedAudioFile(AudioCodec::FLAC, ".flac"); }

TEST(ExportAudioMixdown, WriteAudioFileWavRoutesToPcm)
{
    // PCM_S16LE must produce a valid RIFF/WAVE just like writeWav().
    MixdownResult mix;
    mix.samples.resize(48000 * 2, 0.0f);
    mix.totalFrames = 48000;
    mix.duration    = 1.0;
    mix.sampleRate  = 48000;
    mix.channels    = 2;

    auto path = std::filesystem::temp_directory_path() / "test_export_audioonly_pcm.wav";
    std::filesystem::remove(path);

    EXPECT_TRUE(AudioMixdown::writeAudioFile(mix, path, AudioCodec::PCM_S16LE, 0));
    ASSERT_TRUE(std::filesystem::exists(path));
    std::ifstream in(path, std::ios::binary);
    char riff[4] = {};
    in.read(riff, 4);
    EXPECT_EQ(std::string(riff, 4), "RIFF");
    in.close();
    std::filesystem::remove(path);
}

// ── Audio FX chain integration in the export mixdown ─────────────────────────

namespace {

/// Write a stereo PCM-16 WAV tone; returns the path (empty on failure).
std::filesystem::path writeToneWav(double seconds, float amp, uint32_t sr)
{
    auto path = std::filesystem::temp_directory_path() / "test_export_fx_tone.wav";
    std::ofstream f(path, std::ios::binary);
    if (!f) return {};

    const uint16_t channels = 2, bits = 16;
    const auto frames = static_cast<uint32_t>(seconds * sr);
    const uint32_t dataSize = frames * channels * (bits / 8);
    const uint32_t byteRate = sr * channels * (bits / 8);
    const uint16_t blockAlign = channels * (bits / 8);
    const uint32_t fileSize = 36 + dataSize;
    const uint32_t fmtSize = 16; const uint16_t pcm = 1;

    auto w32 = [&](uint32_t v){ f.write(reinterpret_cast<const char*>(&v), 4); };
    auto w16 = [&](uint16_t v){ f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4); w32(fileSize); f.write("WAVE", 4);
    f.write("fmt ", 4); w32(fmtSize); w16(pcm); w16(channels);
    w32(sr); w32(byteRate); w16(blockAlign); w16(bits);
    f.write("data", 4); w32(dataSize);

    for (uint32_t i = 0; i < frames; ++i) {
        const float v = amp * std::sin(2.0f * 3.14159265f * 440.0f * i / sr);
        const auto s = static_cast<int16_t>(std::clamp(v, -1.0f, 1.0f) * 32767.0f);
        w16(static_cast<uint16_t>(s)); w16(static_cast<uint16_t>(s));
    }
    return path;
}

float mixRms(const MixdownResult& r)
{
    if (r.samples.empty()) return 0.0f;
    double acc = 0.0;
    for (float s : r.samples) acc += static_cast<double>(s) * s;
    return static_cast<float>(std::sqrt(acc / r.samples.size()));
}

} // namespace

TEST(ExportAudioMixdown, ClipFxChainAffectsMix)
{
    const uint32_t sr = 48000;
    auto wav = writeToneWav(0.5, 0.8f, sr);
    ASSERT_FALSE(wav.empty());

    Timeline tl;
    Track* at = tl.addAudioTrack("Audio 1");
    ASSERT_NE(at, nullptr);

    auto clip = std::make_unique<AudioClip>();
    clip->setMediaPath(wav.string());
    clip->setSampleRate(sr);
    clip->setChannels(2);
    clip->setTimelineIn(0);
    clip->setDuration(secondsToTicks(0.5));
    clip->setSourceDuration(secondsToTicks(0.5));
    AudioClip* rawClip = clip.get();
    at->addClip(std::move(clip));

    AudioMixdownConfig cfg;
    cfg.sampleRate = sr;
    cfg.channels = 2;

    AudioMixdown mixdown;
    auto dry = mixdown.mix(tl, cfg);
    if (!dry.isValid() || mixRms(dry) < 1e-4f) {
        std::filesystem::remove(wav);
        GTEST_SKIP() << "No audio backend available to read WAV";
    }

    // Apply a -6 dB output trim via the clip's EQ; the mix should ~halve.
    auto* eq = static_cast<audiofx::ParametricEQ*>(
        rawClip->audioFx().add(audiofx::ProcessorKind::ParametricEQ));
    eq->setOutputGainDb(-6.0206f);  // 0.5x linear

    auto wet = mixdown.mix(tl, cfg);
    ASSERT_TRUE(wet.isValid());

    EXPECT_NEAR(mixRms(wet), mixRms(dry) * 0.5f, mixRms(dry) * 0.05f);

    std::filesystem::remove(wav);
}

// ═════════════════════════════════════════════════════════════════════════════
// RenderQueue job management
// ═════════════════════════════════════════════════════════════════════════════

TEST(ExportRenderQueue, AddJob)
{
    RenderQueue queue;

    ExportJobConfig cfg;
    cfg.outputPath = "test_output.mp4";
    cfg.outputWidth = 1920;
    cfg.outputHeight = 1080;

    uint32_t id = queue.addJob(cfg);
    EXPECT_EQ(id, 1u);

    auto jobs = queue.jobs();
    ASSERT_EQ(jobs.size(), 1u);
    EXPECT_EQ(jobs[0]->id, 1u);
    EXPECT_EQ(jobs[0]->status.load(), JobStatus::Queued);
}

TEST(ExportRenderQueue, FullSnapshotSurvivesEditsAndProjectSwitch)
{
    RenderQueue queue;
    ExportJobConfig cfg;
    cfg.outputPath = "immutable_snapshot.mp4";

    auto liveProject = Project::createNew("Queue-Time Project");
    ASSERT_NE(liveProject, nullptr);
    ASSERT_EQ(liveProject->activeSequenceIndex(), 0u);

    Timeline* exportedTimeline = liveProject->addSequence("Queued Sequence");
    ASSERT_NE(exportedTimeline, nullptr);
    ASSERT_GE(exportedTimeline->trackCount(), 1u);

    auto sourceClip = std::make_unique<VideoClip>("C:/media/original.mov");
    sourceClip->setLabel("Queue-Time Clip");
    sourceClip->setTimelineIn(1200);
    sourceClip->setDuration(96000);
    VideoClip* liveClip = sourceClip.get();
    ASSERT_NE(exportedTimeline->track(0)->addClip(std::move(sourceClip)), nullptr);

    // Export a non-active sequence to verify the snapshot aliases the selected
    // sequence by identity/index rather than blindly using Project::timeline().
    const uint32_t id = queue.addJob(cfg, liveProject.get(), exportedTimeline);
    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    ASSERT_TRUE(job->snapshotCaptureError.empty()) << job->snapshotCaptureError;
    ASSERT_NE(job->renderSnapshot, nullptr);
    ASSERT_TRUE(job->renderSnapshot->isFullProject());

    const auto snapshot = job->renderSnapshot;
    EXPECT_NE(snapshot->editVersion, 0u);
    ASSERT_TRUE(snapshot->rangeStartTick.has_value());
    ASSERT_TRUE(snapshot->rangeEndTick.has_value());
    EXPECT_LT(*snapshot->rangeStartTick, *snapshot->rangeEndTick);
    EXPECT_EQ(snapshot->sequenceIndex, 1u);
    ASSERT_EQ(snapshot->project->sequenceCount(), 2u);
    EXPECT_EQ(snapshot->project->activeSequenceIndex(), 1u);
    EXPECT_EQ(snapshot->timeline.get(), snapshot->project->sequence(1));
    EXPECT_FALSE(snapshot->project.owner_before(snapshot->timeline));
    EXPECT_FALSE(snapshot->timeline.owner_before(snapshot->project));
    EXPECT_EQ(snapshot->timeline->name(), "Queued Sequence");
    ASSERT_GE(snapshot->timeline->trackCount(), 1u);
    ASSERT_EQ(snapshot->timeline->track(0)->clipCount(), 1u);
    const auto* capturedClip = dynamic_cast<const VideoClip*>(
        snapshot->timeline->track(0)->clip(0));
    ASSERT_NE(capturedClip, nullptr);
    EXPECT_EQ(capturedClip->mediaPath(), "C:/media/original.mov");
    EXPECT_EQ(capturedClip->label(), "Queue-Time Clip");
    EXPECT_EQ(capturedClip->duration(), 96000);

    // Simulate edits while queued/running, then a complete project switch that
    // destroys every live source object. The retained render graph must remain
    // byte-for-byte at its queue-time state.
    exportedTimeline->setName("Edited After Queue");
    liveClip->setMediaPath("C:/media/replacement.mov");
    liveClip->setLabel("Edited Clip");
    liveClip->setDuration(48000);
    liveProject = Project::createNew("Different Project");

    EXPECT_EQ(snapshot->project->name(), "Queue-Time Project");
    EXPECT_EQ(snapshot->timeline->name(), "Queued Sequence");
    capturedClip = dynamic_cast<const VideoClip*>(
        snapshot->timeline->track(0)->clip(0));
    ASSERT_NE(capturedClip, nullptr);
    EXPECT_EQ(capturedClip->mediaPath(), "C:/media/original.mov");
    EXPECT_EQ(capturedClip->label(), "Queue-Time Clip");
    EXPECT_EQ(capturedClip->duration(), 96000);
}

TEST(ExportRenderQueue, FullSnapshotFailsClosedForForeignTimeline)
{
    RenderQueue queue;
    ExportJobConfig cfg;
    cfg.outputPath = "foreign_timeline.mp4";
    auto project = Project::createNew("Owner");
    Timeline foreignTimeline;

    const uint32_t id = queue.addJob(cfg, project.get(), &foreignTimeline);
    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    EXPECT_EQ(job->renderSnapshot, nullptr);
    EXPECT_FALSE(job->snapshotCaptureError.empty());

    queue.start(nullptr);
    queue.waitForAll();
    const auto failed = queue.job(id);
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(failed->status.load(), JobStatus::Failed);
    EXPECT_EQ(failed->error, failed->snapshotCaptureError);
}

TEST(ExportRenderQueue, AddMultipleJobs)
{
    RenderQueue queue;

    ExportJobConfig cfg;
    cfg.outputPath = "out1.mp4";
    uint32_t id1 = queue.addJob(cfg);

    cfg.outputPath = "out2.mp4";
    uint32_t id2 = queue.addJob(cfg);

    cfg.outputPath = "out3.mp4";
    uint32_t id3 = queue.addJob(cfg);

    EXPECT_EQ(id1, 1u);
    EXPECT_EQ(id2, 2u);
    EXPECT_EQ(id3, 3u);

    EXPECT_EQ(queue.pendingCount(), 3u);
}

TEST(ExportRenderQueue, RemoveQueuedJob)
{
    RenderQueue queue;

    ExportJobConfig cfg;
    cfg.outputPath = "out.mp4";
    uint32_t id = queue.addJob(cfg);

    EXPECT_TRUE(queue.removeJob(id));
    EXPECT_EQ(queue.pendingCount(), 0u);
}

TEST(ExportRenderQueue, RemoveNonexistentJob)
{
    RenderQueue queue;
    EXPECT_FALSE(queue.removeJob(999));
}

TEST(ExportRenderQueue, InitialState)
{
    RenderQueue queue;
    EXPECT_FALSE(queue.isRunning());
    EXPECT_EQ(queue.pendingCount(), 0u);
    EXPECT_TRUE(queue.jobs().empty());
}

TEST(ExportRenderQueue, JobLookup)
{
    RenderQueue queue;

    ExportJobConfig cfg;
    cfg.outputPath = "lookup_test.mp4";
    uint32_t id = queue.addJob(cfg);

    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    EXPECT_EQ(job->id, id);

    EXPECT_EQ(queue.job(999), nullptr);
}

TEST(ExportRenderQueue, CallbacksSet)
{
    RenderQueue queue;

    bool progressCalled = false;
    bool completeCalled = false;

    queue.setProgressCallback([&](uint32_t, const JobProgress&) {
        progressCalled = true;
    });

    queue.setCompleteCallback([&](uint32_t, bool, const std::string&) {
        completeCalled = true;
    });

    // Callbacks should be set but not called yet
    EXPECT_FALSE(progressCalled);
    EXPECT_FALSE(completeCalled);
}

TEST(ExportRenderQueue, JobSequentialIds)
{
    RenderQueue queue;
    ExportJobConfig cfg;

    for (int i = 0; i < 10; ++i) {
        uint32_t id = queue.addJob(cfg);
        EXPECT_EQ(id, static_cast<uint32_t>(i + 1));
    }
}

TEST(ExportRenderQueue, CancelMarksJobAndRemoveAfterFinalize)
{
    // "Remove from Queue" UI flow: cancelJob() then removeJob(). A job that
    // is not Running must be removable, and cancel must set the per-job flag
    // (the old m_cancelFlags map raced; the flag now lives on the job).
    RenderQueue queue;
    ExportJobConfig cfg;
    cfg.outputPath = "cancel_test.mp4";
    uint32_t id = queue.addJob(cfg);

    queue.cancelJob(id);
    auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    EXPECT_TRUE(job->cancelRequested.load());

    EXPECT_TRUE(queue.removeJob(id));
    EXPECT_EQ(queue.job(id), nullptr);
    EXPECT_EQ(queue.pendingCount(), 0u);
}

TEST(ExportRenderQueue, HeldJobReferenceSurvivesRemoval)
{
    // The worker thread keeps its own shared_ptr to the job it is running.
    // Erasing the job from the queue while a reference is held must not
    // invalidate that reference (this was the dangling-ExportJob* crash
    // class when m_jobs stored jobs by value).
    RenderQueue queue;
    ExportJobConfig cfg;
    cfg.outputPath = "held.mp4";
    uint32_t id = queue.addJob(cfg);

    auto held = queue.job(id);
    ASSERT_NE(held, nullptr);
    EXPECT_TRUE(queue.removeJob(id));
    EXPECT_EQ(queue.job(id), nullptr);

    // Still safely readable after removal from the queue.
    EXPECT_EQ(held->id, id);
    EXPECT_EQ(held->status.load(), JobStatus::Queued);
}

// ═════════════════════════════════════════════════════════════════════════════
// =============================================================================
// Fail-closed frame/file integrity
// =============================================================================

namespace {

std::filesystem::path uniqueExportTestPath(const std::string& suffix)
{
    static std::atomic<uint64_t> serial{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path() /
           ("roundtable_export_integrity_" + std::to_string(now) + "_" +
            std::to_string(serial.fetch_add(1)) + suffix);
}

std::string readTestFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

bool waitForRenderQueue(RenderQueue& queue,
                        std::chrono::milliseconds timeout = std::chrono::seconds(15))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (queue.isRunning() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return !queue.isRunning();
}

EncoderConfig proResIntegrityConfig()
{
    EncoderConfig config;
    config.width = 128;
    config.height = 128;
    config.fpsNum = 30;
    config.fpsDen = 1;
    config.codec = EncoderCodec::ProRes;
    config.proresProfile = ProResProfile::HQ;
    config.hwAccel = HardwareAccel::None;
    return config;
}

bool hasProResEncoderForIntegrityTest()
{
    auto encoder = Encoder::create(EncoderCodec::ProRes, HardwareAccel::None);
    if (!encoder || !encoder->init(proResIntegrityConfig()))
        return false;
    encoder->shutdown();
    return true;
}

ExportJobConfig proResIntegrityJob(const std::filesystem::path& path)
{
    ExportJobConfig config;
    config.outputPath = path;
    config.outputWidth = 128;
    config.outputHeight = 128;
    config.encoderConfig = proResIntegrityConfig();
    config.containerFormat = static_cast<uint8_t>(ContainerFormat::MOV);
    config.includeAudio = false;
    config.startFrame = 0;
    config.endFrame = 1;
    return config;
}

std::shared_ptr<CachedFrame> makeIntegrityFrame(uint32_t width,
                                                uint32_t height,
                                                uint32_t padding = 0)
{
    auto frame = std::make_shared<CachedFrame>();
    frame->width = width;
    frame->height = height;
    frame->stride = width * 4u + padding;
    frame->pixels.resize(static_cast<size_t>(frame->stride) * height, 0x70);
    return frame;
}

TEST(ExportProject, OptionalProjectAudioRange)
{
    const char* source = std::getenv("ROUNDTABLE_EXPORT_PROFILE_PROJECT");
    if (!source || !*source) GTEST_SKIP() << "ROUNDTABLE_EXPORT_PROFILE_PROJECT not set";
    ProjectSerializer serializer;
    auto project = serializer.load(std::string(source));
    ASSERT_TRUE(project && project->timeline());
    const char* start = std::getenv("ROUNDTABLE_EXPORT_PROFILE_SECONDS");
    const double startSeconds = start && *start ? std::stod(start) : 0.0;
    ASSERT_GE(startSeconds, 0);
    ASSERT_GE(ticksToSeconds(project->timeline()->duration()), startSeconds + 4.0);
    ExportJobConfig config;
    config.audioOnly = true;
    config.audioConfig.codec = AudioCodec::PCM_S16LE;
    config.audioConfig.startTime = startSeconds;
    config.audioConfig.endTime = startSeconds + 4.0;
    config.outputPath = uniqueExportTestPath("_project_audio.wav");
    struct Cleanup {
        std::filesystem::path temp;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(temp, ec); }
    } cleanup{config.outputPath};
    RenderQueue queue;
    const auto id = queue.addJob(config, project.get(), project->timeline());
    queue.start(nullptr, id);
    queue.waitForAll();
    ASSERT_EQ(queue.job(id)->status.load(), JobStatus::Completed) << queue.job(id)->error;
    AudioFile decoded;
    ASSERT_TRUE(decoded.open(config.outputPath));
    const auto samples = decoded.readAll();
    ASSERT_EQ(samples.size(), 4u * 48000u * 2u);
    float peak = 0;
    for (float sample : samples) {
        ASSERT_TRUE(std::isfinite(sample));
        peak = std::max(peak, std::abs(sample));
    }
    std::cout << "EXPORT_AUDIO_PROFILE start=" << startSeconds << " frames="
              << samples.size() / 2 << " peak=" << peak << std::endl;
    // A silent selection is legitimate. Never treat it as evidence of audible output.
}

TEST(ExportRenderQueue, ReversedRangeNeverFallsBackToWholeSequence)
{
    const auto output = uniqueExportTestPath("_backwards");
    auto config = proResIntegrityJob(output);
    config.encoderConfig.codec = EncoderCodec::ImageSequence;
    config.startFrame = 10;
    config.endFrame = 4;
    RenderQueue queue;
    queue.setFrameRenderCallback([](auto...) {
        ADD_FAILURE() << "An invalid range must not render";
        return makeIntegrityFrame(128, 128);
    });
    const auto id = queue.addJob(config);
    queue.start(nullptr);
    queue.waitForAll();
    EXPECT_EQ(queue.job(id)->status.load(), JobStatus::Failed);
    EXPECT_NE(queue.job(id)->error.find("range"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(output));
}

#ifdef ROUNDTABLE_HAS_FFMPEG
void expectPngPixel(const std::filesystem::path& path, int red, int green, int blue, int alpha)
{
    const auto bytes = readTestFile(path);
    ASSERT_FALSE(bytes.empty());
    const auto* codec = avcodec_find_decoder(AV_CODEC_ID_PNG);
    struct Decode {
        AVCodecContext* ctx;
        AVPacket* pkt = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        ~Decode() { av_frame_free(&frame); av_packet_free(&pkt); avcodec_free_context(&ctx); }
    } decode{avcodec_alloc_context3(codec)};
    ASSERT_TRUE(codec && decode.ctx && decode.pkt && decode.frame);
    ASSERT_GE(avcodec_open2(decode.ctx, codec, nullptr), 0);
    ASSERT_GE(av_new_packet(decode.pkt, static_cast<int>(bytes.size())), 0);
    std::memcpy(decode.pkt->data, bytes.data(), bytes.size());
    ASSERT_GE(avcodec_send_packet(decode.ctx, decode.pkt), 0);
    ASSERT_GE(avcodec_receive_frame(decode.ctx, decode.frame), 0);
    ASSERT_EQ(decode.frame->format, AV_PIX_FMT_RGBA);
    ASSERT_EQ(decode.frame->width, 128);
    ASSERT_EQ(decode.frame->height, 128);
    const auto* pixel = decode.frame->data[0] + 127 * decode.frame->linesize[0];
    EXPECT_EQ(pixel[0], red);
    EXPECT_EQ(pixel[1], green);
    EXPECT_EQ(pixel[2], blue);
    EXPECT_EQ(pixel[3], alpha);
}

TEST(ExportIntegrity, ImageSequencePreservesColorAlphaAndRangeWithoutStartingAudioJob)
{
    auto output = uniqueExportTestPath("_frames");
    output += std::filesystem::path(u"_\u65e5\u672c\u8a9e");
    Timeline timeline;
    RenderQueue queue;
    ExportJobConfig queued;
    queued.audioOnly = true;
    queued.outputPath = uniqueExportTestPath("_unselected.wav");
    const auto unselected = queue.addJob(queued, &timeline);
    auto config = proResIntegrityJob(output);
    config.encoderConfig.codec = EncoderCodec::ImageSequence;
    config.preserveAlpha = true;
    config.startFrame = 7;
    config.endFrame = 10;
    config.encoderConfig.fpsNum = 30000;
    config.encoderConfig.fpsDen = 1001;
    config.includeAudio = true;
    std::vector<int64_t> ticks;
    queue.setFrameRenderCallback([&](int64_t tick, int64_t, uint32_t, uint32_t, bool) {
        ticks.push_back(tick);
        auto frame = makeIntegrityFrame(128, 128, 8);
        frame->premultipliedAlpha = true;
        for (unsigned y = 0; y < frame->height; ++y) {
            auto* p = frame->pixels.data() + y * frame->stride;
            p[0] = ticks.size() == 2 ? 128 : 0;
            p[1] = 0;
            p[2] = ticks.size() == 1 ? 255 : 0;
            p[3] = ticks.size() == 1 ? 255 : ticks.size() == 2 ? 128 : 0;
        }
        return frame;
    });
    const auto id = queue.addJob(config, &timeline);
    queue.start(nullptr, id);
    queue.waitForAll();
    ASSERT_EQ(queue.job(id)->status.load(), JobStatus::Completed) << queue.job(id)->error;
    EXPECT_EQ(queue.job(unselected)->status.load(), JobStatus::Queued);
    EXPECT_FALSE(std::filesystem::exists(queued.outputPath));
    ASSERT_EQ(ticks.size(), 3u);
    for (int i = 0; i < 3; ++i)
        EXPECT_EQ(ticks[i], frameIndexToTick(7 + i, 30000, 1001));
    expectPngPixel(output / "frame_000000.png", 255, 0, 0, 255);
    expectPngPixel(output / "frame_000001.png", 0, 0, 255, 128);
    expectPngPixel(output / "frame_000002.png", 0, 0, 0, 0);
    EXPECT_FALSE(std::filesystem::exists(output / "frame_000003.png"));
    const auto manifest = readTestFile(output / "manifest.json");
    EXPECT_NE(manifest.find("\"sourceFirstFrame\": 7"), std::string::npos);
    EXPECT_NE(manifest.find("\"frames\": 3"), std::string::npos);
    EXPECT_NE(manifest.find("\"audio\": \"audio.wav\""), std::string::npos);
    const auto audio = validateExportFile(output / "audio.wav", 0, 0, 0, 0, 0, {}, {4805, 48000, 2});
    EXPECT_TRUE(audio.ok) << audio.error;
    const auto repeat = queue.addJob(config, &timeline);
    queue.start(nullptr, repeat);
    queue.waitForAll();
    EXPECT_EQ(queue.job(repeat)->status.load(), JobStatus::Failed);
    EXPECT_EQ(ticks.size(), 3u);
    EXPECT_EQ(readTestFile(output / "manifest.json"), manifest);
    std::filesystem::remove_all(output);
}

TEST(ExportIntegrity, OpaqueSequenceFlattensStraightPixelsAgainstBlackExactlyOnce)
{
    const auto output = uniqueExportTestPath("_flattened");
    auto config = proResIntegrityJob(output);
    config.encoderConfig.codec = EncoderCodec::ImageSequence;
    config.endFrame = 3;
    RenderQueue queue;
    unsigned index = 0;
    queue.setFrameRenderCallback([&](auto...) {
        auto frame = makeIntegrityFrame(128, 128);
        frame->premultipliedAlpha = index == 1;
        for (unsigned y = 0; y < frame->height; ++y) {
            auto* p = frame->pixels.data() + y * frame->stride;
            p[0] = p[1] = 0;
            p[2] = frame->premultipliedAlpha ? 128 : 255;
            p[3] = index == 2 ? 0 : 128;
        }
        ++index;
        return frame;
    });
    const auto id = queue.addJob(config);
    queue.start(nullptr);
    queue.waitForAll();
    ASSERT_EQ(queue.job(id)->status.load(), JobStatus::Completed) << queue.job(id)->error;
    expectPngPixel(output / "frame_000000.png", 128, 0, 0, 255);
    expectPngPixel(output / "frame_000001.png", 128, 0, 0, 255);
    expectPngPixel(output / "frame_000002.png", 0, 0, 0, 255);
    std::filesystem::remove_all(output);
}

TEST(ExportIntegrity, CancelImageSequenceRemovesPrivateStagingOnly)
{
    const auto root = uniqueExportTestPath("_sequence_cancel");
    ASSERT_TRUE(std::filesystem::create_directory(root));
    const auto destination = root / "frames";
    auto config = proResIntegrityJob(destination);
    config.encoderConfig.codec = EncoderCodec::ImageSequence;
    config.endFrame = 3;
    RenderQueue queue;
    queue.setFrameRenderCallback([](auto...) { return makeIntegrityFrame(128, 128); });
    queue.setProgressCallback([&](uint32_t id, const JobProgress& progress) {
        if (progress.percent > 0) queue.cancelJob(id);
    });
    const auto id = queue.addJob(config);
    queue.start(nullptr);
    queue.waitForAll();
    EXPECT_EQ(queue.job(id)->status.load(), JobStatus::Cancelled) << queue.job(id)->error;
    EXPECT_TRUE(std::filesystem::is_empty(root));
    std::filesystem::remove_all(root);
}

TEST(ExportIntegrity, WebMDecodesAv1AndOpusWithNonIntegralMillisecondFrames)
{
    if (!avcodec_find_encoder_by_name("libsvtav1") || !avcodec_find_encoder_by_name("libopus"))
        GTEST_SKIP() << "Requires SVT-AV1 and libopus";
    const auto output = uniqueExportTestPath(".webm");
    auto config = proResIntegrityJob(output);
    config.encoderConfig.codec = EncoderCodec::AV1;
    config.containerFormat = static_cast<uint8_t>(ContainerFormat::WebM);
    config.includeAudio = true;
    config.startFrame = 12;
    config.endFrame = 23;
    config.audioConfig.sampleRate = 44100;
    // Silence before the selected range catches a wrong start even when
    // the encoded duration is right. The source itself needs resampling.
    const auto wav = uniqueExportTestPath("_webm_tone.wav");
    MixdownResult tone;
    tone.sampleRate = 44100;
    tone.channels = 2;
    tone.totalFrames = 44100;
    tone.duration = 1.0;
    tone.samples.resize(88200);
    for (size_t i = 17640; i < 44100; ++i)
        tone.samples[i * 2] = tone.samples[i * 2 + 1] =
            0.45f * static_cast<float>(std::sin(6.283185307 * 330.0 * i / 44100.0));
    ASSERT_TRUE(AudioMixdown::writeWav(tone, wav));
    Timeline timeline;
    auto clip = std::make_unique<AudioClip>();
    clip->setMediaPath(wav.string());
    clip->setSampleRate(44100);
    clip->setChannels(2);
    clip->setDuration(secondsToTicks(1.0));
    clip->setSourceDuration(secondsToTicks(1.0));
    timeline.addAudioTrack("Tone")->addClip(std::move(clip));
    RenderQueue queue;
    queue.setFrameRenderCallback([](auto...) { return makeIntegrityFrame(128, 128); });
    const auto id = queue.addJob(config, &timeline);
    queue.start(nullptr);
    queue.waitForAll();
    ASSERT_EQ(queue.job(id)->status.load(), JobStatus::Completed) << queue.job(id)->error;
    const auto valid = validateExportFile(output, 11, 128, 128, 30, 1, {}, {17600, 48000, 2});
    EXPECT_TRUE(valid.ok) << valid.error;
    const auto bytes = readTestFile(output);
    EXPECT_NE(bytes.find("V_AV1"), std::string::npos);
    EXPECT_NE(bytes.find("A_OPUS"), std::string::npos);
    {
        AudioFile exported;
        ASSERT_TRUE(exported.open(output));
        const auto samples = exported.readAll();
        ASSERT_GE(samples.size(), 4800u);
        EXPECT_GT(*std::max_element(samples.begin(), samples.begin() + 4800), 0.25f);
    }
    std::filesystem::remove(output);
    std::filesystem::remove(wav);
}
#endif

TEST(ExportRenderQueue, ImmediateAudioJobLeavesUnselectedVideoQueued)
{
    const auto output = uniqueExportTestPath("_single.wav");
    Timeline timeline;
    RenderQueue queue;
    auto queued = proResIntegrityJob(uniqueExportTestPath("_unselected.mov"));
    const auto first = queue.addJob(queued, &timeline);
    ExportJobConfig config;
    config.audioOnly = true;
    config.audioConfig.codec = AudioCodec::PCM_S16LE;
    config.audioConfig.endTime = 0.25;
    config.outputPath = output;
    const auto second = queue.addJob(config, &timeline);
    queue.start(nullptr, second);
    queue.waitForAll();
    EXPECT_EQ(queue.job(first)->status.load(), JobStatus::Queued);
    EXPECT_FALSE(queue.job(first)->cancelRequested.load());
    EXPECT_EQ(queue.job(second)->status.load(), JobStatus::Completed) << queue.job(second)->error;
    EXPECT_EQ(queue.pendingCount(), 1u);
    EXPECT_TRUE(std::filesystem::exists(output));
    std::filesystem::remove(output);
}

TEST(ExportRenderQueue, CancelAtAudioFinalizationPreservesPreviousDestinationAndOtherRows)
{
    const auto output = uniqueExportTestPath("_cancel.wav");
    std::ofstream(output, std::ios::binary) << "original";
    Timeline timeline;
    RenderQueue queue;
    ExportJobConfig config;
    config.audioOnly = true;
    config.audioConfig.codec = AudioCodec::PCM_S16LE;
    config.audioConfig.endTime = 0.125;
    config.outputPath = output;
    const auto first = queue.addJob(config, &timeline);
    const auto second = queue.addJob(config, &timeline);
    queue.setProgressCallback([&](uint32_t id, const auto&) {
        if (queue.jobStatusText(id) == "Writing audio file...") queue.cancelAll();
    });
    queue.start(nullptr, second);
    queue.waitForAll();
    EXPECT_EQ(queue.job(second)->status.load(), JobStatus::Cancelled);
    EXPECT_EQ(queue.job(first)->status.load(), JobStatus::Queued);
    EXPECT_FALSE(queue.job(first)->cancelRequested.load());
    EXPECT_EQ(readTestFile(output), "original");
    std::filesystem::remove(output);
}

TEST(ExportPreflight, TerminalDependencyFailurePreventsFrameRenderAndPublication)
{
    const auto output = uniqueExportTestPath("_preflight.mov");
    {
        std::ofstream prior(output, std::ios::binary);
        prior << "prior destination";
    }

    auto project = Project::createNew("Preflight Failure");
    ASSERT_NE(project, nullptr);
    ASSERT_NE(project->timeline(), nullptr);

    RenderQueue queue;
    std::atomic<int> frameCalls{0};
    std::atomic<int> preflightCalls{0};
    queue.setSnapshotResourcePreflightCallback(
        [&](const std::shared_ptr<const ExportRenderSnapshot>&) {
            ++preflightCalls;
            RenderPreflightResult result;
            result.status = RenderResultStatus::MissingMedia;
            result.totalResources = 1;
            result.warning = "Media is offline: missing.mov";
            return result;
        });
    queue.setFrameRenderCallback(
        [&](int64_t, int64_t, uint32_t, uint32_t, bool) {
            ++frameCalls;
            return makeIntegrityFrame(128, 128);
        });

    const uint32_t id = queue.addJob(
        proResIntegrityJob(output), project.get(), project->timeline());
    queue.start(nullptr);
    ASSERT_TRUE(waitForRenderQueue(queue));

    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    EXPECT_EQ(job->status.load(), JobStatus::Failed);
    EXPECT_EQ(job->error, "Media is offline: missing.mov");
    EXPECT_EQ(preflightCalls.load(), 1);
    EXPECT_EQ(frameCalls.load(), 0);
    EXPECT_EQ(readTestFile(output), "prior destination");
    std::filesystem::remove(output);
}

TEST(ExportPreflight, PendingDependencyCanBeCanceledBeforeFrameRender)
{
    const auto output = uniqueExportTestPath("_preflight_cancel.mov");
    auto project = Project::createNew("Preflight Cancel");
    ASSERT_NE(project, nullptr);
    ASSERT_NE(project->timeline(), nullptr);

    RenderQueue queue;
    std::atomic<int> frameCalls{0};
    std::atomic<int> preflightCalls{0};
    queue.setSnapshotResourcePreflightCallback(
        [&](const std::shared_ptr<const ExportRenderSnapshot>&) {
            ++preflightCalls;
            RenderPreflightResult result;
            result.status = RenderResultStatus::Pending;
            result.totalResources = 1;
            result.pendingResources = 1;
            result.warning = "Opening media";
            return result;
        });
    queue.setFrameRenderCallback(
        [&](int64_t, int64_t, uint32_t, uint32_t, bool) {
            ++frameCalls;
            return makeIntegrityFrame(128, 128);
        });

    const uint32_t id = queue.addJob(
        proResIntegrityJob(output), project.get(), project->timeline());
    queue.start(nullptr);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(2);
    while (preflightCalls.load() == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_GT(preflightCalls.load(), 0);
    queue.cancelJob(id);
    ASSERT_TRUE(waitForRenderQueue(queue));

    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    EXPECT_EQ(job->status.load(), JobStatus::Cancelled);
    EXPECT_EQ(frameCalls.load(), 0);
    EXPECT_FALSE(std::filesystem::exists(output));
}

TEST(ExportPreflight, PendingDependencyBecomesReadyBeforeSuccessfulRender)
{
    if (!hasProResEncoderForIntegrityTest())
        GTEST_SKIP() << "ProRes encoder unavailable in this FFmpeg build";

    const auto output = uniqueExportTestPath("_preflight_ready.mov");
    auto project = Project::createNew("Preflight Ready");
    ASSERT_NE(project, nullptr);
    ASSERT_NE(project->timeline(), nullptr);

    RenderQueue queue;
    std::atomic<int> frameCalls{0};
    std::atomic<int> preflightCalls{0};
    queue.setSnapshotResourcePreflightCallback(
        [&](const std::shared_ptr<const ExportRenderSnapshot>&) {
            RenderPreflightResult result;
            result.totalResources = 1;
            const int call = ++preflightCalls;
            if (call == 1) {
                result.status = RenderResultStatus::Pending;
                result.pendingResources = 1;
            } else {
                result.status = RenderResultStatus::Ready;
                result.readyResources = 1;
            }
            return result;
        });
    queue.setFrameRenderCallback(
        [&](int64_t, int64_t, uint32_t, uint32_t, bool) {
            ++frameCalls;
            return makeIntegrityFrame(128, 128);
        });

    const uint32_t id = queue.addJob(
        proResIntegrityJob(output), project.get(), project->timeline());
    queue.start(nullptr);
    ASSERT_TRUE(waitForRenderQueue(queue));

    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    EXPECT_EQ(job->status.load(), JobStatus::Completed) << job->error;
    EXPECT_GE(preflightCalls.load(), 2);
    EXPECT_EQ(frameCalls.load(), 1);
    EXPECT_TRUE(std::filesystem::exists(output));
    std::filesystem::remove(output);
}

// A full export with audio: video packets and the audio mix are muxed as
// they are produced. The file must hold every frame and exactly the same
// audio as the mix written on its own.
TEST(ExportIntegrity, ExportWithAudioMuxesTheMixAlongsideTheVideo)
{
    if (!hasProResEncoderForIntegrityTest())
        GTEST_SKIP() << "ProRes encoder unavailable in this FFmpeg build";

    const auto wav = uniqueExportTestPath("_tone.wav");
    {
        MixdownResult tone;
        tone.sampleRate = 48000;
        tone.channels = 2;
        tone.totalFrames = 48000 * 3;
        tone.duration = 3.0;
        tone.samples.resize(static_cast<size_t>(tone.totalFrames) * 2);
        for (int64_t i = 0; i < tone.totalFrames; ++i) {
            const float v = 0.4f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 330.0 * i / 48000.0));
            tone.samples[static_cast<size_t>(i) * 2] = v;
            tone.samples[static_cast<size_t>(i) * 2 + 1] = -v;
        }
        ASSERT_TRUE(AudioMixdown::writeWav(tone, wav));
    }

    auto project = Project::createNew("Export With Audio");
    ASSERT_NE(project, nullptr);
    Timeline* timeline = project->timeline();
    ASSERT_NE(timeline, nullptr);
    Track* audioTrack = timeline->addAudioTrack("A1");
    ASSERT_NE(audioTrack, nullptr);
    auto clip = std::make_unique<AudioClip>();
    clip->setMediaPath(wav.string());
    clip->setSampleRate(48000);
    clip->setChannels(2);
    clip->setTimelineIn(0);
    clip->setDuration(secondsToTicks(2.0));
    clip->setSourceDuration(secondsToTicks(3.0));
    audioTrack->addClip(std::move(clip));

    const auto destination = uniqueExportTestPath("_with_audio.mov");
    ExportJobConfig config = proResIntegrityJob(destination);
    config.includeAudio = true;
    config.endFrame = 60;   // 2 s at 30 fps
    config.audioConfig.sampleRate = 48000;
    config.audioConfig.channels = 2;
    config.audioConfig.startTime = 0.0;
    config.audioConfig.endTime = 2.0;

    RenderQueue queue;
    queue.setSnapshotResourcePreflightCallback(
        [](const std::shared_ptr<const ExportRenderSnapshot>&) {
            RenderPreflightResult result;
            result.status = RenderResultStatus::Ready;
            return result;
        });
    queue.setFrameRenderCallback(
        [](int64_t, int64_t, uint32_t, uint32_t, bool) { return makeIntegrityFrame(128, 128); });
    const uint32_t id = queue.addJob(config, project.get(), timeline);
    queue.start(nullptr);
    ASSERT_TRUE(waitForRenderQueue(queue));
    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    ASSERT_EQ(job->status.load(), JobStatus::Completed) << job->error;

    const auto valid = validateExportFile(destination, 60, 128, 128, 30, 1);
    EXPECT_TRUE(valid.ok) << valid.error;
    {
        PacketDemuxer packets;
        ASSERT_TRUE(packets.open(destination.string()));
        EncodedPacket packet{};
        ASSERT_TRUE(packets.readFrame(0, packet));
        const auto firstPts = packet.pts;
        ASSERT_TRUE(packets.readFrame(1, packet));
        EXPECT_GT(packet.pts, firstPts);
        ASSERT_TRUE(packets.readFrame(40, packet));
        ASSERT_TRUE(packets.readFrame(0, packet));
        EXPECT_EQ(packet.pts, firstPts);
        EXPECT_FALSE(packets.readFrame(60, packet));
    }
    EXPECT_FALSE(validateExportFile(destination, 60, 128, 128, 30, 1, {},
                                    {96000, 48000, 1}).ok);
    EXPECT_FALSE(validateExportFile(destination, 60, 128, 128, 30, 1, {},
                                    {96000, 48000, 2}, [] { return true; }).ok);

    // The same mix written straight to AAC (the muxer's encoder settings).
    AudioMixdown mixdown;
    const MixdownResult mix = mixdown.mix(*timeline, config.audioConfig);
    ASSERT_TRUE(mix.isValid());
    const auto reference = uniqueExportTestPath("_reference.m4a");
    ASSERT_TRUE(AudioMixdown::writeAudioFile(mix, reference, AudioCodec::AAC, 192000));

    AudioFile exported, direct;
    ASSERT_TRUE(exported.open(destination));
    ASSERT_TRUE(direct.open(reference));
    const auto exportedAudio = exported.readAll();
    const auto directAudio = direct.readAll();
    ASSERT_FALSE(directAudio.empty());
    EXPECT_EQ(exportedAudio, directAudio);

    std::filesystem::remove(destination);
    std::filesystem::remove(reference);
    std::filesystem::remove(wav);
}

} // namespace

TEST(ExportIntegrity, RejectsIncompleteFramePayloadsAndAcceptsPaddedRows)
{
    EXPECT_FALSE(validateExportFrame(nullptr, 64, 32, false).valid);

    CachedFrame frame;
    frame.width = 64;
    frame.height = 32;
    frame.stride = 64 * 4;
    EXPECT_FALSE(validateExportFrame(&frame, 64, 32, false).valid);

    frame.pixels.resize(static_cast<size_t>(frame.stride) * frame.height);
    EXPECT_TRUE(validateExportFrame(&frame, 64, 32, false).valid);
    EXPECT_FALSE(validateExportFrame(&frame, 65, 32, false).valid);

    frame.stride = 64 * 4 + 16;
    frame.pixels.resize(static_cast<size_t>(frame.stride) * frame.height);
    const auto padded = validateExportFrame(&frame, 64, 32, false);
    EXPECT_TRUE(padded.valid);
    EXPECT_TRUE(padded.needsBgraRepack);

    frame.depth = 16;
    frame.rgba16fStride = 64 * 8;
    frame.rgba16f.resize(static_cast<size_t>(frame.rgba16fStride) * frame.height);
    const auto highDepth = validateExportFrame(&frame, 64, 32, true);
    EXPECT_TRUE(highDepth.valid);
    EXPECT_TRUE(highDepth.useRgba16f);

    frame.rgba16f.pop_back();
    const auto safeFallback = validateExportFrame(&frame, 64, 32, true);
    EXPECT_TRUE(safeFallback.valid);
    EXPECT_FALSE(safeFallback.useRgba16f);
}

TEST(ExportIntegrity, AtomicPublicationPreservesOrReplacesDestination)
{
    const auto destination = uniqueExportTestPath(".mov");
    const auto staged = uniqueExportTestPath(".partial");
    {
        std::ofstream out(destination, std::ios::binary);
        out << "prior";
    }

    std::string error;
    EXPECT_FALSE(publishStagedExport(staged, destination, error));
    EXPECT_EQ(readTestFile(destination), "prior");

    {
        std::ofstream out(staged, std::ios::binary);
        out << "validated-new-output";
    }
    EXPECT_TRUE(publishStagedExport(staged, destination, error)) << error;
    EXPECT_EQ(readTestFile(destination), "validated-new-output");
    EXPECT_FALSE(std::filesystem::exists(staged));

    std::filesystem::remove(destination);
}

#ifdef ROUNDTABLE_HAS_FFMPEG
TEST(ExportIntegrity, PersistentCompositeFailureRetriesAndPreservesPriorOutput)
{
    if (!hasProResEncoderForIntegrityTest())
        GTEST_SKIP() << "ProRes encoder unavailable in this FFmpeg build";

    const auto destination = uniqueExportTestPath(".mov");
    {
        std::ofstream out(destination, std::ios::binary);
        out << "known-prior-output";
    }

    RenderQueue queue;
    std::atomic<int> attempts{0};
    std::atomic<int> wrongTickAttempts{0};
    queue.setFrameRenderCallback(
        [&](int64_t tick, int64_t nextTick, uint32_t, uint32_t, bool) {
            ++attempts;
            if (tick != 0 || nextTick != -1)
                ++wrongTickAttempts;
            return std::shared_ptr<CachedFrame>{};
        });
    const uint32_t id = queue.addJob(proResIntegrityJob(destination));
    queue.start(nullptr);

    ASSERT_TRUE(waitForRenderQueue(queue));
    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    EXPECT_EQ(job->status.load(), JobStatus::Failed);
    EXPECT_EQ(attempts.load(), 3);
    EXPECT_EQ(wrongTickAttempts.load(), 0);
    EXPECT_EQ(job->progress.currentFrame.load(), 0);
    EXPECT_EQ(readTestFile(destination), "known-prior-output");

    std::filesystem::remove(destination);
}

TEST(ExportIntegrity, ExplicitCompositeFailureDoesNotRetry)
{
    if (!hasProResEncoderForIntegrityTest())
        GTEST_SKIP() << "ProRes encoder unavailable in this FFmpeg build";

    const auto destination = uniqueExportTestPath(".mov");
    {
        std::ofstream out(destination, std::ios::binary);
        out << "known-prior-output";
    }

    RenderQueue queue;
    std::atomic<int> attempts{0};
    queue.setSnapshotFrameRenderResultCallback(
        [&](const std::shared_ptr<const ExportRenderSnapshot>&,
            int64_t tick, int64_t, uint32_t, uint32_t, bool, bool) {
            ++attempts;
            RenderResult result;
            result.timelineTick = tick;
            result.status = RenderResultStatus::MissingMedia;
            result.diagnostics.status = result.status;
            result.diagnostics.warning = "source file is offline";
            return result;
        });
    const uint32_t id = queue.addJob(proResIntegrityJob(destination));
    queue.start(nullptr);

    ASSERT_TRUE(waitForRenderQueue(queue));
    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    EXPECT_EQ(job->status.load(), JobStatus::Failed);
    EXPECT_EQ(attempts.load(), 1);
    EXPECT_NE(job->error.find("MissingMedia: source file is offline"),
              std::string::npos);
    EXPECT_EQ(readTestFile(destination), "known-prior-output");

    std::filesystem::remove(destination);
}

TEST(ExportIntegrity, Nv12FramesEncodeAndBgraFramesStillFallBack)
{
    // An 8-bit 4:2:0 job takes NV12 frames (the GPU export conversion) and,
    // frame by frame, still accepts a BGRA one (a cached or blank frame).
    // The export panel's preview is rebuilt from the NV12 as small BGRA.
    const auto destination = uniqueExportTestPath(".mp4");
    constexpr uint32_t w = 128, h = 128;
    constexpr int frames = 12;
    RenderQueue queue;
    std::atomic<int> bgraFrames{0};
    queue.setFrameRenderCallback(
        [&](int64_t tick, int64_t, uint32_t, uint32_t, bool) {
            const int64_t index = tick / 1600;   // 48000 ticks/s at 30 fps
            if (index == 3) {
                ++bgraFrames;
                return makeIntegrityFrame(w, h);
            }
            auto frame = std::make_shared<CachedFrame>();
            frame->width = w;
            frame->height = h;
            frame->nv12Stride = w + 4;            // padded rows, as the GPU writes
            frame->nv12Size = static_cast<size_t>(frame->nv12Stride) * h * 3 / 2;
            auto bytes = std::make_shared<std::vector<uint8_t>>(frame->nv12Size, 128);
            std::fill(bytes->begin(), bytes->begin() + frame->nv12Stride * h, 126);
            frame->nv12 = std::shared_ptr<const uint8_t>(bytes, bytes->data());
            return frame;
        });
    ExportJobConfig config;
    config.outputPath = destination;
    config.outputWidth = w;
    config.outputHeight = h;
    config.encoderConfig.width = w;
    config.encoderConfig.height = h;
    config.encoderConfig.fpsNum = 30;
    config.encoderConfig.fpsDen = 1;
    config.encoderConfig.codec = EncoderCodec::H264;
    config.encoderConfig.hwAccel = HardwareAccel::None;
    config.containerFormat = static_cast<uint8_t>(ContainerFormat::MP4);
    config.includeAudio = false;
    config.startFrame = 0;
    config.endFrame = frames;
    // The preview as the panel polls it (the queue drops it when the job ends).
    std::mutex previewMutex;
    std::shared_ptr<const CachedFrame> preview;
    queue.setProgressCallback([&](uint32_t, const JobProgress&) {
        auto latest = queue.latestFrame();
        std::lock_guard lock(previewMutex);
        if (latest) preview = std::move(latest);
    });
    const uint32_t id = queue.addJob(config);
    queue.start(nullptr);

    ASSERT_TRUE(waitForRenderQueue(queue));
    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    ASSERT_EQ(job->status.load(), JobStatus::Completed) << job->error;
    EXPECT_EQ(bgraFrames.load(), 1);
    const auto valid = validateExportFile(destination, frames, w, h, 30, 1);
    EXPECT_TRUE(valid.ok) << valid.error;

    // The last preview came from NV12 frame 8: a quarter-size mid grey.
    std::lock_guard lock(previewMutex);
    ASSERT_NE(preview, nullptr);
    EXPECT_EQ(preview->width, w / 4);
    EXPECT_EQ(preview->height, h / 4);
    ASSERT_FALSE(preview->pixels.empty());
    EXPECT_NEAR(preview->pixels[0], 128, 2);
    EXPECT_NEAR(preview->pixels[2], 128, 2);
    std::filesystem::remove(destination);
}

TEST(ExportIntegrity, RetrySuccessPublishesOnlyExactDecodableTimeline)
{
    if (!hasProResEncoderForIntegrityTest())
        GTEST_SKIP() << "ProRes encoder unavailable in this FFmpeg build";

    const auto destination = uniqueExportTestPath(".mov");
    {
        std::ofstream out(destination, std::ios::binary);
        out << "prior";
    }

    RenderQueue queue;
    std::atomic<int> attempts{0};
    std::atomic<int> wrongTickAttempts{0};
    queue.setFrameRenderCallback(
        [&](int64_t tick, int64_t nextTick, uint32_t, uint32_t, bool) {
            if (tick != 0 || nextTick != -1)
                ++wrongTickAttempts;
            const int attempt = ++attempts;
            if (attempt == 1)
                return std::shared_ptr<CachedFrame>{};
            if (attempt == 2)
                return makeIntegrityFrame(64, 64); // wrong dimensions
            return makeIntegrityFrame(128, 128, 16); // valid padded BGRA
        });
    const uint32_t id = queue.addJob(proResIntegrityJob(destination));
    queue.start(nullptr);

    ASSERT_TRUE(waitForRenderQueue(queue));
    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    ASSERT_EQ(job->status.load(), JobStatus::Completed) << job->error;
    EXPECT_EQ(attempts.load(), 3);
    EXPECT_EQ(wrongTickAttempts.load(), 0);

    const auto valid = validateExportFile(destination, 1, 128, 128, 30, 1);
    EXPECT_TRUE(valid.ok) << valid.error;
    EXPECT_EQ(valid.decodedFrames, 1);

    const auto wrongCount = validateExportFile(destination, 2, 128, 128, 30, 1);
    EXPECT_FALSE(validateExportFile(destination, 1, 128, 128, 30, 1, {},
                                    {1600, 48000, 2}).ok);
    EXPECT_FALSE(wrongCount.ok);

    const auto truncated = uniqueExportTestPath("_truncated.mov");
    std::filesystem::copy_file(destination, truncated,
                               std::filesystem::copy_options::overwrite_existing);
    const auto originalSize = std::filesystem::file_size(truncated);
    ASSERT_GT(originalSize, 32u);
    std::filesystem::resize_file(truncated, 32);
    EXPECT_FALSE(validateExportFile(truncated, 1, 128, 128, 30, 1).ok);

    std::filesystem::remove(truncated);
    std::filesystem::remove(destination);
}
#endif

// Total: ~50 tests
// ═════════════════════════════════════════════════════════════════════════════

// =============================================================================
// SmartRenderAnalyzer — passthrough planning (cleanup audit section 5.3)
//
// The production queue accepts only complete, compact, single-source plans
// for intra codecs. Detailed per-frame plans are useful for eligibility tests.
// =============================================================================

#include "SmartRenderAnalyzer.h"
#include "timeline/OpacityMask.h"

namespace {

constexpr int64_t kTpfAt30 = 1600;  // 48000 ticks/s at 30 fps

/// An identity VideoClip that matches the default EncoderConfig
/// (h264, 1920x1080, 30 fps) — passthrough-eligible by construction.
std::unique_ptr<VideoClip> makeIdentityVideoClip(int64_t inFrames, int64_t durFrames)
{
    auto vc = std::make_unique<VideoClip>();
    vc->setMediaPath("C:/test/source.mp4");
    vc->setSourceResolution(1920, 1080);
    vc->setSourceFps(30.0);
    vc->setSourceCodecName("h264");
    vc->setSourceDuration(10 * 60 * 48000);
    vc->setTimelineIn(inFrames * kTpfAt30);
    vc->setDuration(durFrames * kTpfAt30);
    return vc;
}

} // namespace

TEST(SmartRenderAnalyzer, IdentityClipAllPassthrough)
{
    Timeline tl;
    auto* vt = tl.addVideoTrack("V1");
    vt->addClip(makeIdentityVideoClip(0, 90));

    EncoderConfig enc;  // h264, 1920x1080, 30 fps
    auto plan = analyzeSmartRender(tl, enc, 1920, 1080, 0, 90);

    EXPECT_EQ(plan.totalFrames, 90);
    EXPECT_EQ(plan.passthroughCount, 90);
    EXPECT_EQ(plan.reEncodeCount, 0);
    // Source-frame mapping: timelineIn==0, sourceIn==0 -> frame f reads f
    ASSERT_TRUE(plan.passthroughFrames.count(0));
    EXPECT_EQ(plan.passthroughFrames.at(0).sourceFrame, 0);
    ASSERT_TRUE(plan.passthroughFrames.count(89));
    EXPECT_EQ(plan.passthroughFrames.at(89).sourceFrame, 89);
    EXPECT_EQ(plan.passthroughFrames.at(0).mediaPath, "C:/test/source.mp4");
}

TEST(SmartRenderAnalyzer, CompactPlanTracksCutsAndRejectsMultipleSources)
{
    Timeline timeline;
    auto* track = timeline.addVideoTrack("V1");
    track->addClip(makeIdentityVideoClip(0, 30));
    auto second = makeIdentityVideoClip(30, 30);
    second->setSourceIn(90 * kTpfAt30);
    auto* raw = second.get();
    track->addClip(std::move(second));
    auto plan = analyzeSmartRender(timeline, {}, 1920, 1080, 0, 60, true);
    EXPECT_EQ(plan.passthroughCount, 60);
    EXPECT_TRUE(plan.passthroughFrames.empty());
    ASSERT_EQ(plan.runs.size(), 2u);
    EXPECT_EQ(plan.runs[1].firstOutput, 30);
    EXPECT_EQ(plan.runs[1].firstSource, 90);
    raw->setMediaPath("other.mp4");
    plan = analyzeSmartRender(timeline, {}, 1920, 1080, 0, 60, true);
    EXPECT_EQ(plan.reEncodeCount, 60);
    EXPECT_TRUE(plan.runs.empty());
}

TEST(SmartRenderAnalyzer, CaptionOverlayDisqualifiesTheCompletePacketCopy)
{
    Timeline timeline;
    timeline.addVideoTrack("V1")->addClip(makeIdentityVideoClip(0, 30));
    auto* overlay = timeline.addVideoTrack("Captions");
    overlay->setCaptionTrack(true);
    auto caption = std::make_unique<CaptionClip>();
    caption->setTimelineIn(3 * kTpfAt30);
    caption->setDuration(10 * kTpfAt30);
    overlay->addClip(std::move(caption));
    auto plan = analyzeSmartRender(timeline, {}, 1920, 1080, 0, 30, true);
    EXPECT_EQ(plan.reEncodeCount, 30);
    EXPECT_TRUE(plan.runs.empty());
    plan = analyzeSmartRender(timeline, {}, 1920, 1080, 0, 30);
    EXPECT_EQ(plan.reEncodeCount, 10);
    EXPECT_EQ(plan.passthroughCount, 20);
}

TEST(SmartRenderAnalyzer, SourceInOffsetMapsSourceFrames)
{
    Timeline tl;
    auto* vt = tl.addVideoTrack("V1");
    auto clip = makeIdentityVideoClip(10, 60);   // starts at timeline frame 10
    clip->setSourceIn(20 * kTpfAt30);            // trimmed 20 frames into source
    vt->addClip(std::move(clip));

    EncoderConfig enc;
    auto plan = analyzeSmartRender(tl, enc, 1920, 1080, 0, 70);

    // Frames [0,10) are a gap -> re-encode; [10,70) are passthrough.
    EXPECT_EQ(plan.passthroughCount, 60);
    EXPECT_EQ(plan.reEncodeCount, 10);
    // Export frame 10 = clip local frame 0 = source frame 20
    ASSERT_TRUE(plan.passthroughFrames.count(10));
    EXPECT_EQ(plan.passthroughFrames.at(10).sourceFrame, 20);
    ASSERT_TRUE(plan.passthroughFrames.count(69));
    EXPECT_EQ(plan.passthroughFrames.at(69).sourceFrame, 79);
    EXPECT_FALSE(plan.passthroughFrames.count(9));
}

TEST(SmartRenderAnalyzer, StartFrameWindowIsZeroBasedInPlan)
{
    Timeline tl;
    auto* vt = tl.addVideoTrack("V1");
    vt->addClip(makeIdentityVideoClip(0, 90));

    EncoderConfig enc;
    // Export only frames [30, 60) -> plan keys are 0-based within the window.
    auto plan = analyzeSmartRender(tl, enc, 1920, 1080, 30, 60);

    EXPECT_EQ(plan.totalFrames, 30);
    EXPECT_EQ(plan.passthroughCount, 30);
    ASSERT_TRUE(plan.passthroughFrames.count(0));
    EXPECT_EQ(plan.passthroughFrames.at(0).sourceFrame, 30);
}

TEST(SmartRenderAnalyzer, DisqualifiersForceReEncode)
{
    // Each mutation must disqualify every frame from passthrough.
    struct Case {
        const char* name;
        std::function<void(VideoClip&)> mutate;
    };
    const Case cases[] = {
        { "position",   [](VideoClip& c){ c.positionX().setDefaultValue(50.0f); } },
        { "scale",      [](VideoClip& c){ c.scaleX().setDefaultValue(1.5f); } },
        { "rotation",   [](VideoClip& c){ c.rotation().setDefaultValue(15.0f); } },
        { "shutter",    [](VideoClip& c){ c.shutterAngle().setDefaultValue(180.0f); } },
        { "opacity",    [](VideoClip& c){ c.opacity().setDefaultValue(0.5f); } },
        { "opacityKf",  [](VideoClip& c){ c.opacity().addKeyframe(0, 1.0f); } },
        { "speed",      [](VideoClip& c){ c.setSpeed(0.5); } },
        { "speedRamp",  [](VideoClip& c){ c.speedRamp().setDefaultValue(2.0f); } },
        { "frameBlend",  [](VideoClip& c){ c.setTimeInterpolation(TimeInterpolation::FrameBlending); } },
        { "opticalFlow", [](VideoClip& c){ c.setTimeInterpolation(TimeInterpolation::OpticalFlow); } },
        { "crop",       [](VideoClip& c){ c.setCrop(5.0f, 0.0f, 0.0f, 0.0f); } },
        { "blendMode",  [](VideoClip& c){ c.setBlendMode(3); } },
        { "mask",       [](VideoClip& c){ c.addMask(OpacityMask{}); } },
        { "resolution", [](VideoClip& c){ c.setSourceResolution(1280, 720); } },
        { "codec",      [](VideoClip& c){ c.setSourceCodecName("hevc"); } },
        { "fps",        [](VideoClip& c){ c.setSourceFps(24.0); } },
        { "disabled",   [](VideoClip& c){ c.setEnabled(false); } },
    };

    for (const auto& cs : cases) {
        Timeline tl;
        auto* vt = tl.addVideoTrack("V1");
        auto clip = makeIdentityVideoClip(0, 30);
        cs.mutate(*clip);
        vt->addClip(std::move(clip));

        EncoderConfig enc;
        auto plan = analyzeSmartRender(tl, enc, 1920, 1080, 0, 30);
        EXPECT_EQ(plan.passthroughCount, 0) << "disqualifier: " << cs.name;
        EXPECT_EQ(plan.reEncodeCount, 30)   << "disqualifier: " << cs.name;
    }
}

TEST(SmartRenderAnalyzer, OverlappingClipsReEncode)
{
    Timeline tl;
    auto* v1 = tl.addVideoTrack("V1");
    auto* v2 = tl.addVideoTrack("V2");
    v1->addClip(makeIdentityVideoClip(0, 60));
    v2->addClip(makeIdentityVideoClip(30, 60));   // overlaps [30,60)

    EncoderConfig enc;
    auto plan = analyzeSmartRender(tl, enc, 1920, 1080, 0, 90);

    // [0,30) single clip, [30,60) two clips, [60,90) single clip.
    EXPECT_EQ(plan.passthroughCount, 60);
    EXPECT_EQ(plan.reEncodeCount, 30);
    EXPECT_TRUE(plan.passthroughFrames.count(0));
    EXPECT_FALSE(plan.passthroughFrames.count(45));
    EXPECT_TRUE(plan.passthroughFrames.count(75));
}

TEST(SmartRenderAnalyzer, MutedTrackClipIgnored)
{
    Timeline tl;
    auto* vt = tl.addVideoTrack("V1");
    vt->addClip(makeIdentityVideoClip(0, 30));
    vt->setMuted(true);

    EncoderConfig enc;
    auto plan = analyzeSmartRender(tl, enc, 1920, 1080, 0, 30);

    // No active clips -> nothing to pass through.
    EXPECT_EQ(plan.passthroughCount, 0);
    EXPECT_EQ(plan.reEncodeCount, 30);
}

TEST(SmartRenderAnalyzer, ImageSequenceNeverPassthrough)
{
    Timeline tl;
    auto* vt = tl.addVideoTrack("V1");
    vt->addClip(makeIdentityVideoClip(0, 30));

    EncoderConfig enc;
    enc.codec = EncoderCodec::ImageSequence;
    auto plan = analyzeSmartRender(tl, enc, 1920, 1080, 0, 30);

    EXPECT_EQ(plan.passthroughCount, 0);
    EXPECT_EQ(plan.reEncodeCount, 30);
}

TEST(SmartRenderAnalyzer, CodecToSourceNameMapping)
{
    EXPECT_STREQ(encoderCodecToSourceName(EncoderCodec::H264), "h264");
    EXPECT_STREQ(encoderCodecToSourceName(EncoderCodec::H265), "hevc");
    EXPECT_STREQ(encoderCodecToSourceName(EncoderCodec::AV1), "av1");
    EXPECT_STREQ(encoderCodecToSourceName(EncoderCodec::ProRes), "prores");
    EXPECT_STREQ(encoderCodecToSourceName(EncoderCodec::DNxHR), "dnxhd");
    EXPECT_STREQ(encoderCodecToSourceName(EncoderCodec::ImageSequence), "");
}

// Queuing with the UI's published render snapshot shares its immutable
// sequences (no project copy) and picks the exported sequence by id; a
// snapshot that lacks the sequence falls back to the save/load capture.
TEST(ExportRenderQueue, PublishedSnapshotIsSharedNotCopied)
{
    RenderQueue queue;
    ExportJobConfig cfg;
    cfg.outputPath = "published_snapshot.mp4";
    cfg.outputWidth = 1920;
    cfg.outputHeight = 1080;

    auto project = Project::createNew("Published Snapshot Project");
    Timeline* exported = project->addSequence("Exported");
    auto clip = std::make_unique<VideoClip>("C:/media/published.mov");
    clip->setDuration(96000);
    ASSERT_NE(exported->track(0)->addClip(std::move(clip)), nullptr);

    SnapshotPublisher publisher;
    publisher.bind(project.get(), project->sequence(0));
    ASSERT_TRUE(publisher.publish());
    const auto published = publisher.latest();
    ASSERT_EQ(published->sequences.size(), 2u);

    const uint32_t id = queue.addJob(cfg, project.get(), exported, published);
    const auto job = queue.job(id);
    ASSERT_NE(job, nullptr);
    ASSERT_TRUE(job->snapshotCaptureError.empty()) << job->snapshotCaptureError;
    const auto snapshot = job->renderSnapshot;
    ASSERT_NE(snapshot, nullptr);
    EXPECT_EQ(snapshot->project, nullptr);
    EXPECT_EQ(snapshot->timeline, published->sequences[1]) << "shared, not copied";
    EXPECT_EQ(snapshot->sequenceIndex, 1u);
    EXPECT_EQ(snapshot->sequenceAt(0), published->sequences[0].get());
    EXPECT_NE(snapshot->editVersion, 0u);   // own export version (per-service)
    ASSERT_TRUE(snapshot->rangeStartTick.has_value());
    ASSERT_TRUE(snapshot->rangeEndTick.has_value());

    // Edits after queuing never reach the job.
    exported->track(0)->clip(0)->setLabel("Edited after queuing");
    EXPECT_NE(snapshot->timeline->track(0)->clip(0)->label(), "Edited after queuing");

    // A snapshot without the exported sequence: capture the project instead.
    Timeline* other = project->addSequence("Not Published");
    const uint32_t fallbackId = queue.addJob(cfg, project.get(), other, published);
    const auto fallback = queue.job(fallbackId);
    ASSERT_NE(fallback, nullptr);
    ASSERT_NE(fallback->renderSnapshot, nullptr);
    EXPECT_TRUE(fallback->renderSnapshot->isFullProject());
}
