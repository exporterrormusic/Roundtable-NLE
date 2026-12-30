/*
 * IndexedVideoFixture.h - a small test video whose frame i shows i as
 * black/white stripes, and the reader for those stripes. Shared by the
 * MediaPool frame tests (test_export_decode, test_frame_request).
 *
 * Software-decoded MPEG-4, GOP 45 with 2 B-frames, so decoders run the
 * reorder and frame-threaded paths; or ProRes, where every frame is a
 * keyframe and decoders run on slice threads.
 */
#pragma once

#ifdef ROUNDTABLE_HAS_FFMPEG

#include <cache/FrameCache.h>

#include <algorithm>
#include <cstdint>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
}

namespace rt_test {

using rt::CachedFrame;

constexpr int kW = 128, kH = 64, kFps = 30, kFrames = 150, kBits = 8, kGop = 45;

struct IndexedVideoOptions
{
    /// Marks the stream BT.709 limited range; untagged, its 64-line height
    /// makes decoders assume SD BT.601, which only ProRes's GPU converter does.
    bool          tagBt709{false};
    /// Set: ProRes in this 10-bit format, with coloured chroma and an alpha
    /// ramp if it has alpha, in a .mov whatever the path's extension.
    AVPixelFormat proRes{AV_PIX_FMT_NONE};
    int           width{kW};
    int           height{kH};
    int           frames{kFrames};
};

/// 128x64 MPEG-4 mp4: GOP 45 with 2 B-frames; frame i shows i in binary.
inline bool writeIndexedVideo(const std::string& path, const IndexedVideoOptions& options = {})
{
    const bool proRes = options.proRes != AV_PIX_FMT_NONE;
    const int width = options.width, height = options.height;
    const AVCodec* codec = proRes ? avcodec_find_encoder_by_name("prores_ks")
                                  : avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    if (!codec) return false;
    AVFormatContext* fmt = nullptr;
    if (avformat_alloc_output_context2(&fmt, nullptr, proRes ? "mov" : nullptr, path.c_str()) < 0)
        return false;
    AVStream* st = avformat_new_stream(fmt, nullptr);
    AVCodecContext* enc = avcodec_alloc_context3(codec);
    enc->width = width;
    enc->height = height;
    enc->pix_fmt = proRes ? options.proRes : AV_PIX_FMT_YUV420P;
    enc->time_base = AVRational{1, kFps};
    enc->framerate = AVRational{kFps, 1};
    if (!proRes) {
        enc->gop_size = kGop;
        enc->max_b_frames = 2;
        enc->bit_rate = 2'000'000;
    }
    if (options.tagBt709) {
        enc->color_primaries = AVCOL_PRI_BT709;
        enc->color_trc       = AVCOL_TRC_BT709;
        enc->colorspace      = AVCOL_SPC_BT709;
        enc->color_range     = AVCOL_RANGE_MPEG;
    }
    if (fmt->oformat->flags & AVFMT_GLOBALHEADER) enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    bool ok = avcodec_open2(enc, codec, nullptr) >= 0 &&
              avcodec_parameters_from_context(st->codecpar, enc) >= 0;
    st->time_base = enc->time_base;
    ok = ok && avio_open(&fmt->pb, path.c_str(), AVIO_FLAG_WRITE) >= 0 &&
         avformat_write_header(fmt, nullptr) >= 0;

    AVFrame* frame = av_frame_alloc();
    frame->format = enc->pix_fmt;
    frame->width = width;
    frame->height = height;
    ok = ok && av_frame_get_buffer(frame, 0) >= 0;
    AVPacket* pkt = av_packet_alloc();
    auto drain = [&](AVFrame* in) {
        if (avcodec_send_frame(enc, in) < 0) return false;
        while (avcodec_receive_packet(enc, pkt) == 0) {
            // Without a duration the last frame has none, the file reads as
            // 30.2 fps, and every frame-number → time mapping drifts.
            if (pkt->duration <= 0) pkt->duration = 1;
            av_packet_rescale_ts(pkt, enc->time_base, st->time_base);
            pkt->stream_index = st->index;
            if (av_interleaved_write_frame(fmt, pkt) < 0) return false;
        }
        return true;
    };
    const AVPixFmtDescriptor* format = av_pix_fmt_desc_get(enc->pix_fmt);
    // `value` is an 8-bit one.
    const auto put = [&](int plane, int x, int y, int value) {
        uint8_t* row = frame->data[plane] + y * frame->linesize[plane];
        if (const int depth = format->comp[plane].depth; depth > 8)
            reinterpret_cast<uint16_t*>(row)[x] = static_cast<uint16_t>(value << (depth - 8));
        else
            row[x] = static_cast<uint8_t>(value);
    };
    const int chromaW = AV_CEIL_RSHIFT(width, format->log2_chroma_w);
    const int chromaH = AV_CEIL_RSHIFT(height, format->log2_chroma_h);
    for (int i = 0; ok && i < options.frames; ++i) {
        ok = av_frame_make_writable(frame) >= 0;
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                const int bit = std::min(x / (kW / kBits), kBits - 1);
                put(0, x, y, ((i >> bit) & 1) ? 235 : 16);
                if (format->nb_components == 4) put(3, x, y, 128 + (x + i) % 128);
            }
        for (int y = 0; y < chromaH; ++y)
            for (int x = 0; x < chromaW; ++x) {
                put(1, x, y, proRes ? 112 + (x + i) % 32 : 128);
                put(2, x, y, proRes ? 112 + (y + i) % 32 : 128);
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

/// Frame index read from the stripes of a BGRA frame (-1 if unreadable).
inline int frameIndexOf(const CachedFrame* frame)
{
    if (!frame || frame->pixels.empty() || frame->width < static_cast<uint32_t>(kW))
        return -1;
    const int stripe = kW / kBits;
    const uint8_t* row = frame->pixels.data() + (kH / 2) * frame->stride;
    int index = 0;
    for (int bit = 0; bit < kBits; ++bit)
        if (row[(bit * stripe + stripe / 2) * 4 + 1] > 128) index |= (1 << bit);
    return index;
}

} // namespace rt_test

#endif // ROUNDTABLE_HAS_FFMPEG
