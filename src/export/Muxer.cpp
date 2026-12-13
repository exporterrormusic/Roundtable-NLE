/*
 * Muxer.cpp — FFmpeg-based multiplexer.
 */

#include "Muxer.h"
#include "Encoder.h"
#include "PathUtils.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <limits>
#include <memory>

#ifdef ROUNDTABLE_HAS_FFMPEG
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libswresample/swresample.h>
}
#endif

namespace rt {

const char* containerFormatName(ContainerFormat fmt) noexcept
{
    switch (fmt) {
        case ContainerFormat::MP4:  return "MP4";
        case ContainerFormat::MOV:  return "MOV";
        case ContainerFormat::MKV:  return "MKV";
        case ContainerFormat::WebM: return "WebM";
        case ContainerFormat::AVI:  return "AVI";
        default:                    return "Unknown";
    }
}

const char* containerFormatExtension(ContainerFormat fmt) noexcept
{
    switch (fmt) {
        case ContainerFormat::MP4:  return ".mp4";
        case ContainerFormat::MOV:  return ".mov";
        case ContainerFormat::MKV:  return ".mkv";
        case ContainerFormat::WebM: return ".webm";
        case ContainerFormat::AVI:  return ".avi";
        default:                    return ".mp4";
    }
}

Muxer::Muxer() = default;

Muxer::~Muxer()
{
    if (m_isOpen) close();
}

#ifdef ROUNDTABLE_HAS_FFMPEG

bool Muxer::open(const MuxerConfig& config, bool deferHeader)
{
    if (m_isOpen && !close()) return false;
    m_lastError.clear();
    if (config.format == ContainerFormat::WebM &&
        (config.videoCodecContext ? config.videoCodecContext->codec_id : config.videoCodecId)
            != AV_CODEC_ID_AV1) {
        m_lastError = "Muxer: WebM export requires AV1 video and uses Opus instead of AAC";
        return false;
    }
    m_config = config;
    m_videoPtsWritten = 0;
    m_audioPtsWritten = 0;
    m_headerWritten = false;

    // Determine format short name
    const char* fmtName = nullptr;
    switch (config.format) {
        case ContainerFormat::MP4:  fmtName = "mp4"; break;
        case ContainerFormat::MOV:  fmtName = "mov"; break;
        case ContainerFormat::MKV:  fmtName = "matroska"; break;
        case ContainerFormat::WebM: fmtName = "webm"; break;
        case ContainerFormat::AVI:  fmtName = "avi"; break;
        default: fmtName = "mp4"; break;
    }

    int ret = avformat_alloc_output_context2(&m_fmtCtx, nullptr, fmtName,
                                              pathToUtf8(config.outputPath).c_str());
    if (ret < 0 || !m_fmtCtx) {
        m_lastError = "Muxer: Failed to create output context";
        spdlog::error("{}", m_lastError);
        return false;
    }

    // Add video stream
    const AVCodec* vcodec = avcodec_find_encoder(static_cast<AVCodecID>(config.videoCodecId));
    if (!vcodec) vcodec = avcodec_find_encoder(AV_CODEC_ID_H264);

    m_videoStream = avformat_new_stream(m_fmtCtx, vcodec);
    if (!m_videoStream) {
        m_lastError = "Muxer: Failed to create video stream";
        avformat_free_context(m_fmtCtx); m_fmtCtx = nullptr;
        return false;
    }
    m_videoStream->id = 0;
    m_videoStream->time_base = {config.videoFpsDen, config.videoFpsNum};
    m_videoStream->avg_frame_rate = {config.videoFpsNum, config.videoFpsDen};
    m_videoStream->r_frame_rate   = {config.videoFpsNum, config.videoFpsDen};

    auto* vpar = m_videoStream->codecpar;

    if (config.videoCodecContext) {
        // Copy the full opened codec context — crucially this brings
        // extradata (SPS/PPS / hvcC / AV1 seq header), pixel format,
        // profile/level, color metadata and sample aspect ratio into
        // the container. Without this the file plays in lenient
        // demuxers (VLC) but is rejected by strict editors and players.
        int pret = avcodec_parameters_from_context(vpar, config.videoCodecContext);
        if (pret < 0) {
            m_lastError = "Muxer: Failed to copy codec parameters from encoder";
            spdlog::error("{}", m_lastError);
            avformat_free_context(m_fmtCtx); m_fmtCtx = nullptr;
            return false;
        }
        if (config.videoCodecContext->extradata_size <= 0)
            spdlog::warn("Muxer: encoder produced no extradata — strict "
                         "players may still reject the file (check that "
                         "AV_CODEC_FLAG_GLOBAL_HEADER was set before open)");
    } else {
        // Fallback: minimal params (e.g. smart-render passthrough with
        // no live encoder context available).
        vpar->codec_type = AVMEDIA_TYPE_VIDEO;
        vpar->codec_id   = vcodec ? vcodec->id : AV_CODEC_ID_H264;
        vpar->width      = static_cast<int>(config.videoWidth);
        vpar->height     = static_cast<int>(config.videoHeight);
    }

    // Add audio stream if enabled
    if (config.hasAudio) {
        m_audioStream = avformat_new_stream(m_fmtCtx, nullptr);
        if (!m_audioStream) {
            m_lastError = "Muxer: Failed to create audio stream";
            avformat_free_context(m_fmtCtx);
            m_fmtCtx = nullptr;
            m_videoStream = nullptr;
            return false;
        }
        {
            m_audioStream->id = 1;
            m_audioStream->time_base = {1, static_cast<int>(config.audioSampleRate)};

            auto* apar = m_audioStream->codecpar;
            apar->codec_type    = AVMEDIA_TYPE_AUDIO;
            apar->codec_id      = config.format == ContainerFormat::WebM
                ? AV_CODEC_ID_OPUS : AV_CODEC_ID_AAC;
            apar->sample_rate   = static_cast<int>(config.audioSampleRate);
            apar->ch_layout.nb_channels = config.audioChannels;
            apar->bit_rate      = config.audioBitrate;
        }
    }

    // Open output file
    if (!(m_fmtCtx->oformat->flags & AVFMT_NOFILE)) {
        ret = avio_open(&m_fmtCtx->pb, pathToUtf8(config.outputPath).c_str(), AVIO_FLAG_WRITE);
        if (ret < 0) {
            m_lastError = "Muxer: Failed to open output file: " + pathToUtf8(config.outputPath);
            spdlog::error("{}", m_lastError);
            avformat_free_context(m_fmtCtx); m_fmtCtx = nullptr;
            return false;
        }
    }

    m_isOpen = true;

    // Write header (unless caller wants to defer it)
    if (!deferHeader) {
        if (!writeHeader()) return false;
    }

    spdlog::info("Muxer: Opened {} ({})", pathToUtf8(config.outputPath),
                 containerFormatName(config.format));
    return true;
}

bool Muxer::writeHeader()
{
    if (!m_fmtCtx) return false;
    if (m_headerWritten) return true;  // already done

    int ret = avformat_write_header(m_fmtCtx, nullptr);
    if (ret < 0) {
        m_lastError = "Muxer: Failed to write header";
        spdlog::error("{}", m_lastError);
        close();
        return false;
    }
    m_headerWritten = true;
    spdlog::info("Muxer: Header written — stream time_base={}/{} avg_fps={}/{}",
                 m_videoStream->time_base.num, m_videoStream->time_base.den,
                 m_videoStream->avg_frame_rate.num, m_videoStream->avg_frame_rate.den);
    return true;
}

bool Muxer::writeVideoPacket(const EncodedPacket& packet)
{
    if (!m_isOpen || !m_videoStream) return false;

    AVPacket avpkt;
    memset(&avpkt, 0, sizeof(avpkt));
    avpkt.data     = const_cast<uint8_t*>(packet.data);
    avpkt.size     = packet.size;
    avpkt.pts      = packet.pts;
    avpkt.dts      = packet.dts;
    avpkt.duration = packet.duration;
    avpkt.stream_index = m_videoStream->index;
    if (packet.isKeyframe) avpkt.flags |= AV_PKT_FLAG_KEY;

    av_packet_rescale_ts(&avpkt, {m_config.videoFpsDen, m_config.videoFpsNum},
                          m_videoStream->time_base);

    int ret = av_interleaved_write_frame(m_fmtCtx, &avpkt);
    if (ret < 0) {
        m_lastError = "Muxer: Failed to write video packet";
        return false;
    }

    m_videoPtsWritten = packet.pts;
    return true;
}

// ── Persistent audio encoder for writeAudioData() ─────────────────────────────

struct Muxer::AudioEncoder {
    AVCodecContext* ctx{nullptr};
    SwrContext*     swr{nullptr};
    AVFrame*        frame{nullptr};
    AVPacket*       pkt{nullptr};
    int64_t         pts{0};
    uint16_t        channels{0};
    // Interleaved input waiting for a whole encoder frame. AAC accepts a
    // short frame only as the last one, so a short frame mid-stream (from a
    // caller's arbitrary block size) would end the stream.
    std::vector<float> fifo;

    ~AudioEncoder()
    {
        av_packet_free(&pkt);
        av_frame_free(&frame);
        swr_free(&swr);
        avcodec_free_context(&ctx);
    }
};

namespace {
#ifdef ROUNDTABLE_HAS_FFMPEG
/// Convert one frame's worth of interleaved float, encode it, and write
/// the packets it produces. False when the encoder rejects the frame.
bool encodeAudioFrame(AVFormatContext* fmtCtx, AVStream* stream, AVCodecContext* ctx,
                      SwrContext* swr, AVFrame* frame, AVPacket* pkt, int64_t& pts,
                      const float* samples, int frames)
{
    const uint8_t* srcData[] = { reinterpret_cast<const uint8_t*>(samples) };
    if (av_frame_make_writable(frame) < 0) return false;
    frame->nb_samples = frames;
    if (swr_convert(swr, frame->extended_data, frames, srcData, frames) != frames)
        return false;

    frame->pts = pts;
    pts += frames;

    if (avcodec_send_frame(ctx, frame) < 0) return false;

    int status;
    while ((status = avcodec_receive_packet(ctx, pkt)) == 0) {
        pkt->stream_index = stream->index;
        av_packet_rescale_ts(pkt, ctx->time_base, stream->time_base);
        const int written = av_interleaved_write_frame(fmtCtx, pkt);
        av_packet_unref(pkt);
        if (written < 0) return false;
    }
    return status == AVERROR(EAGAIN);
}
#endif
} // namespace

void Muxer::initAudioEncoder(uint32_t sampleRate, uint16_t channels)
{
#ifdef ROUNDTABLE_HAS_FFMPEG
    if (m_audioEnc || !m_audioStream) return;

    const bool opus = m_config.format == ContainerFormat::WebM;
    const AVCodec* acodec = opus ? avcodec_find_encoder_by_name("libopus")
                                 : avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!acodec) {
        m_lastError = opus ? "Muxer: libopus encoder unavailable for WebM"
                           : "Muxer: AAC encoder unavailable";
        return;
    }

    auto enc = std::make_unique<AudioEncoder>();
    enc->ctx = avcodec_alloc_context3(acodec);
    if (!enc->ctx) return;

    enc->ctx->sample_fmt  = opus ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_FLTP;
    enc->ctx->sample_rate = static_cast<int>(sampleRate);
    enc->ctx->bit_rate    = m_config.audioBitrate > 0 ? m_config.audioBitrate : 192000;
    av_channel_layout_default(&enc->ctx->ch_layout, channels);
    enc->ctx->time_base   = {1, enc->ctx->sample_rate};

    if (m_fmtCtx->oformat->flags & AVFMT_GLOBALHEADER)
        enc->ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    if (avcodec_open2(enc->ctx, acodec, nullptr) < 0) {
        m_lastError = std::string("Muxer: Failed to open audio encoder ") + acodec->name;
        return;
    }

    if (enc->ctx->frame_size <= 0 ||
        avcodec_parameters_from_context(m_audioStream->codecpar, enc->ctx) < 0)
        return;

    // Resample interleaved float → planar float
    if (swr_alloc_set_opts2(&enc->swr,
                            &enc->ctx->ch_layout, enc->ctx->sample_fmt, enc->ctx->sample_rate,
                            &enc->ctx->ch_layout, AV_SAMPLE_FMT_FLT, static_cast<int>(sampleRate),
                            0, nullptr) < 0 || !enc->swr || swr_init(enc->swr) < 0) {
        spdlog::error("Muxer: Failed to init SwrContext for writeAudioData");
        return;
    }

    enc->frame = av_frame_alloc();
    if (!enc->frame) return;
    enc->frame->format      = enc->ctx->sample_fmt;
    enc->frame->sample_rate = enc->ctx->sample_rate;
    if (av_channel_layout_copy(&enc->frame->ch_layout, &enc->ctx->ch_layout) < 0) return;
    enc->frame->nb_samples  = enc->ctx->frame_size;
    if (av_frame_get_buffer(enc->frame, 0) < 0) return;

    enc->pkt = av_packet_alloc();
    if (!enc->pkt) return;
    enc->pts = 0;
    enc->channels = channels;

    m_audioEnc = enc.release();
    spdlog::info("Muxer: {} encoder initialized ({}Hz, {}ch)", acodec->name, sampleRate, channels);
#endif
}

bool Muxer::flushAudioEncoder()
{
    if (!m_audioEnc || !m_audioEnc->ctx) return true;

    // The short last frame, then drain the encoder.
    const int tail = static_cast<int>(m_audioEnc->fifo.size() / m_audioEnc->channels);
    if (tail > 0) {
        if (!encodeAudioFrame(m_fmtCtx, m_audioStream, m_audioEnc->ctx, m_audioEnc->swr,
                         m_audioEnc->frame, m_audioEnc->pkt, m_audioEnc->pts,
                         m_audioEnc->fifo.data(), tail)) return false;
        m_audioEnc->fifo.clear();
        m_audioPtsWritten = m_audioEnc->pts;
    }

    if (avcodec_send_frame(m_audioEnc->ctx, nullptr) < 0) return false;
    int status;
    while ((status = avcodec_receive_packet(m_audioEnc->ctx, m_audioEnc->pkt)) == 0) {
        m_audioEnc->pkt->stream_index = m_audioStream->index;
        av_packet_rescale_ts(m_audioEnc->pkt, m_audioEnc->ctx->time_base,
                              m_audioStream->time_base);
        const int written = av_interleaved_write_frame(m_fmtCtx, m_audioEnc->pkt);
        av_packet_unref(m_audioEnc->pkt);
        if (written < 0) return false;
    }
    return status == AVERROR_EOF;
}

bool Muxer::writeAudioData(const float* samples, int64_t frameCount,
                            uint32_t sampleRate, uint16_t channels)
{
#ifdef ROUNDTABLE_HAS_FFMPEG
    if (!m_isOpen || !m_audioStream || !samples || frameCount <= 0)
        return false;

    // Lazily init the audio encoder on first call
    if (!m_audioEnc)
        initAudioEncoder(sampleRate, channels);
    if (!m_audioEnc) {
        if (m_lastError.empty()) m_lastError = "Muxer: Failed to initialize audio encoder";
        return false;
    }

    AudioEncoder& enc = *m_audioEnc;
    if (channels != enc.channels || sampleRate != static_cast<uint32_t>(enc.ctx->sample_rate)) {
        m_lastError = "Muxer: audio format changed mid-stream";
        return false;
    }
    const size_t frameSamples = static_cast<size_t>(enc.ctx->frame_size) * channels;
    enc.fifo.insert(enc.fifo.end(), samples, samples + static_cast<size_t>(frameCount) * channels);

    size_t consumed = 0;
    while (enc.fifo.size() - consumed >= frameSamples) {
        if (!encodeAudioFrame(m_fmtCtx, m_audioStream, enc.ctx, enc.swr, enc.frame,
                              enc.pkt, enc.pts, enc.fifo.data() + consumed,
                              enc.ctx->frame_size)) {
            m_lastError = "Muxer: audio encode error";
            return false;
        }
        consumed += frameSamples;
    }
    enc.fifo.erase(enc.fifo.begin(), enc.fifo.begin() + static_cast<std::ptrdiff_t>(consumed));

    m_audioPtsWritten = m_audioEnc->pts;
    return true;
#else
    (void)samples; (void)frameCount; (void)sampleRate; (void)channels;
    return true;
#endif
}

bool Muxer::writeAudioPacket(const EncodedPacket& packet)
{
    if (!m_isOpen || !m_audioStream) return false;

    AVPacket avpkt;
    memset(&avpkt, 0, sizeof(avpkt));
    avpkt.data     = const_cast<uint8_t*>(packet.data);
    avpkt.size     = packet.size;
    avpkt.pts      = packet.pts;
    avpkt.dts      = packet.dts;
    avpkt.duration = packet.duration;
    avpkt.stream_index = m_audioStream->index;

    int ret = av_interleaved_write_frame(m_fmtCtx, &avpkt);
    if (ret < 0) {
        m_lastError = "Muxer: Failed to write audio packet";
        return false;
    }

    m_audioPtsWritten = packet.pts;
    return true;
}

bool Muxer::close()
{
    m_streamAudio = nullptr;
    if (!m_isOpen) return true;

    // Never retry a failed packet or encode a failed FIFO as a short tail.
    if (m_headerWritten && m_lastError.empty() && !flushAudioEncoder())
        m_lastError = "Muxer: Failed to flush encoded audio";
    delete m_audioEnc;
    m_audioEnc = nullptr;

    if (m_headerWritten && m_fmtCtx) {
        if (av_write_trailer(m_fmtCtx) < 0 && m_lastError.empty())
            m_lastError = "Muxer: Failed to write trailer";
    }

    if (m_fmtCtx) {
        if (!(m_fmtCtx->oformat->flags & AVFMT_NOFILE)) {
            if (avio_closep(&m_fmtCtx->pb) < 0 && m_lastError.empty())
                m_lastError = "Muxer: Failed to flush output file";
        }
        avformat_free_context(m_fmtCtx);
        m_fmtCtx = nullptr;
    }

    m_videoStream = nullptr;
    m_audioStream = nullptr;
    m_isOpen = false;
    m_headerWritten = false;

    spdlog::info("Muxer: Closed");
    return m_lastError.empty();
}

// static
bool Muxer::muxFile(const std::filesystem::path& outputPath,
                     const std::vector<EncodedPacket>& videoPackets,
                     const MuxAudioSource* audio,
                     const MuxerConfig& config)
{
    Muxer mux;
    MuxerConfig cfg = config;
    cfg.outputPath = outputPath;
    if (!mux.beginStream(cfg, audio)) return false;

    for (const auto& pkt : videoPackets) {
        if (!mux.writeStreamVideo(pkt)) {
            spdlog::error("Muxer: Failed at video pts {}", pkt.pts);
            mux.close();
            return false;
        }
    }
    return mux.finishStream();
}

bool Muxer::beginStream(const MuxerConfig& config, const MuxAudioSource* audio)
{
    MuxerConfig cfg = config;
    cfg.hasAudio = audio != nullptr;
    if (audio) {
        if (!audio->pull || audio->sampleRate == 0 || audio->channels == 0) {
            m_lastError = "Muxer: Invalid audio source";
            return false;
        }
        cfg.audioSampleRate = audio->sampleRate;
        cfg.audioChannels = audio->channels;
    }
    m_streamAudio = nullptr;
    m_streamAudioFrames = 0;

    // Open with deferred header so we can set up audio codec params first
    if (!open(cfg, /*deferHeader=*/cfg.hasAudio)) return false;

    // ── Set up the persistent audio encoder BEFORE writing the header ──────
    // initAudioEncoder() copies codec params (incl. extradata) onto the
    // audio stream, so the deferred header is written with correct params.
    // This is the same encoder that does the actual audio encoding — no
    // throwaway context.
    if (cfg.hasAudio && m_audioStream) {
        initAudioEncoder(audio->sampleRate, audio->channels);
        if (!m_audioEnc) {
            if (m_lastError.empty()) m_lastError = "Muxer: Failed to initialize audio encoder";
            close();
            return false;
        }
    }

    // Now write the header with proper codec params
    if (!m_headerWritten && !writeHeader()) return false;

    if (cfg.hasAudio && m_audioEnc) m_streamAudio = audio;
    return true;
}

bool Muxer::writeStreamAudioUntil(int64_t targetFrames)
{
    constexpr int64_t kMaxBlockFrames = 1 << 16;
    while (m_streamAudio && m_streamAudioFrames < targetFrames) {
        const int64_t wanted = std::min(kMaxBlockFrames, targetFrames - m_streamAudioFrames);
        m_streamAudioBlock.resize(static_cast<size_t>(wanted) * m_streamAudio->channels);
        const int64_t got = m_streamAudio->pull(m_streamAudioBlock.data(), wanted);
        if (got < 0 || got > wanted) {
            m_lastError = "Muxer: Audio source read failed";
            m_streamAudio = nullptr;
            return false;
        }
        if (got == 0) {
            m_streamAudio = nullptr;   // the audio is finished
            break;
        }
        if (!writeAudioData(m_streamAudioBlock.data(), got,
                            m_streamAudio->sampleRate, m_streamAudio->channels)) {
            m_streamAudio = nullptr;
            return false;
        }
        m_streamAudioFrames += got;
    }
    return true;
}

bool Muxer::writeStreamVideo(const EncodedPacket& packet)
{
    if (m_streamAudio) {
        // Audio up to this packet's decode time (video time base is
        // fpsDen/fpsNum seconds per tick), so the streams interleave.
        const int64_t ts = packet.dts != AV_NOPTS_VALUE ? packet.dts : packet.pts;
        if (ts != AV_NOPTS_VALUE && ts > 0 && m_config.videoFpsNum > 0) {
            if (!writeStreamAudioUntil(av_rescale(
                ts, static_cast<int64_t>(m_config.videoFpsDen) * m_streamAudio->sampleRate,
                m_config.videoFpsNum))) return false;
        }
    }
    return writeVideoPacket(packet);
}

bool Muxer::finishStream()
{
    // ── The rest of the audio ────────────────────────────────────────────
    const bool complete = m_lastError.empty() &&
        writeStreamAudioUntil(std::numeric_limits<int64_t>::max());
    return close() && complete;
}

#else // !ROUNDTABLE_HAS_FFMPEG

bool Muxer::open(const MuxerConfig&, bool) { m_lastError = "FFmpeg not available"; return false; }
bool Muxer::writeHeader() { m_lastError = "FFmpeg not available"; return false; }
bool Muxer::writeVideoPacket(const EncodedPacket&) { return false; }
bool Muxer::writeAudioData(const float*, int64_t, uint32_t, uint16_t) { return false; }
bool Muxer::writeAudioPacket(const EncodedPacket&) { return false; }
bool Muxer::close() { m_isOpen = false; return true; }
bool Muxer::muxFile(const std::filesystem::path&, const std::vector<EncodedPacket>&,
                     const MuxAudioSource*, const MuxerConfig&) { return false; }
bool Muxer::beginStream(const MuxerConfig&, const MuxAudioSource*) { m_lastError = "FFmpeg not available"; return false; }
bool Muxer::writeStreamVideo(const EncodedPacket&) { return false; }
bool Muxer::finishStream() { return close(); }

#endif // ROUNDTABLE_HAS_FFMPEG

} // namespace rt
