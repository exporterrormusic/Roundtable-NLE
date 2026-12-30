/*
 * VideoDecoder.cpp - Video decoder lifecycle and queries.
 * Init, decode, and seek extracted to VideoDecoderInit.cpp
 * and VideoDecoderDecode.cpp.
 */

#ifdef ROUNDTABLE_HAS_FFMPEG

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}

#include "decode/PlanarFormat.h"
#include "decode/VideoDecoder.h"
#include "PresentationTime.h"
#include <spdlog/spdlog.h>

namespace rt {

// ---- Global user preference -------------------------------------------------

static bool s_forceSoftwareDecode = false;

void setForceSoftwareDecode(bool force) { s_forceSoftwareDecode = force; }
bool forceSoftwareDecode() { return s_forceSoftwareDecode; }

// ---- Constructor / Destructor -----------------------------------------------

VideoDecoder::VideoDecoder()
{
    m_frame   = av_frame_alloc();
    m_hwFrame = av_frame_alloc();
    m_pendingFrame = av_frame_alloc();
    m_packet  = av_packet_alloc();
    m_heldPacket = av_packet_alloc();

    if (!m_frame || !m_hwFrame || !m_pendingFrame || !m_packet || !m_heldPacket) {
        spdlog::error("VideoDecoder: Failed to allocate AVFrame/AVPacket");
    }
}

VideoDecoder::~VideoDecoder()
{
    close();
    av_frame_free(&m_frame);
    av_frame_free(&m_hwFrame);
    av_frame_free(&m_pendingFrame);
    av_packet_free(&m_packet);
    av_packet_free(&m_heldPacket);
}

// ---- Queries -----------------------------------------------------------------

void VideoDecoder::setPictureMemory(std::shared_ptr<PictureMemory> memory)
{
    std::lock_guard lock(m_mutex);
    // An open decoder still asks the old one.
    if (!m_isOpen) m_pictureMemory = std::move(memory);
}

bool VideoDecoder::isHardwareAccelerated() const noexcept
{
    return m_hwAccel;
}

bool VideoDecoder::isFrameThreaded() const noexcept
{
    return m_codecCtx && (m_codecCtx->active_thread_type & FF_THREAD_FRAME);
}

const std::string& VideoDecoder::lastError() const noexcept
{
    return m_lastError;
}

int64_t VideoDecoder::secondsToFrame(double seconds) const noexcept
{
    if (m_info.fps <= 0.0) return 0;
    return static_cast<int64_t>(std::floor(seconds * m_info.fps + 0.5));
}

double VideoDecoder::frameToSeconds(int64_t frame) const noexcept
{
    if (m_info.fps <= 0.0) return 0.0;
    return static_cast<double>(frame) / m_info.fps;
}

double VideoDecoder::ptsToSeconds(int64_t pts) const noexcept
{
    if (m_info.timebaseDen <= 0) return 0.0;
    return (static_cast<double>(pts)-studio2::pictureOrigin(m_fmtCtx,m_info)) *
           m_info.timebaseNum / m_info.timebaseDen;
}

std::optional<PlanarFormat> planarYuv(int avPixelFormat) noexcept
{
    const AVPixFmtDescriptor* d =
        av_pix_fmt_desc_get(static_cast<AVPixelFormat>(avPixelFormat));
    constexpr uint64_t kUnwanted = AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_BE |
        AV_PIX_FMT_FLAG_FLOAT | AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_PAL |
        AV_PIX_FMT_FLAG_BITSTREAM;
    if (!d || !(d->flags & AV_PIX_FMT_FLAG_PLANAR) || (d->flags & kUnwanted) ||
        d->nb_components < 3)
        return std::nullopt;
    for (int i = 0; i < d->nb_components; ++i) {
        const AVComponentDescriptor& c = d->comp[i];
        if (c.plane != i || c.step != (c.depth > 8 ? 2 : 1) || c.offset != 0 ||
            c.shift != 0 || c.depth < 8 || c.depth != d->comp[0].depth)
            return std::nullopt;
    }
    return PlanarFormat{d->comp[0].depth, d->log2_chroma_w, d->log2_chroma_h,
                        d->nb_components == 4};
}

} // namespace rt

#else // !ROUNDTABLE_HAS_FFMPEG

// ---- Stub implementations when FFmpeg is not available -----------------------

#include "decode/PlanarFormat.h"
#include "decode/VideoDecoder.h"
#include <spdlog/spdlog.h>

namespace rt {

VideoDecoder::VideoDecoder() {}
VideoDecoder::~VideoDecoder() { close(); }

bool VideoDecoder::open(const std::filesystem::path&, bool, int, bool)
{
    m_lastError = "FFmpeg not available - video decode disabled";
    spdlog::error("VideoDecoder: {}", m_lastError);
    return false;
}

void VideoDecoder::close() { m_isOpen = false; }
bool VideoDecoder::isOpen() const noexcept { return false; }
const VideoStreamInfo& VideoDecoder::info() const noexcept { return m_info; }
bool VideoDecoder::seek(double, SeekMode) { return false; }
bool VideoDecoder::seekToFrame(int64_t, SeekMode) { return false; }
bool VideoDecoder::advanceTo(double) { return false; }
bool VideoDecoder::decodeNext(DecodedFrame&) { return false; }
void VideoDecoder::startDecodeAhead() {}
void VideoDecoder::setPictureMemory(std::shared_ptr<PictureMemory>) {}
bool VideoDecoder::isHardwareAccelerated() const noexcept { return false; }
bool VideoDecoder::isFrameThreaded() const noexcept { return false; }
bool VideoDecoder::transferHardwareFrame(const DecodedFrame&, DecodedFrame&) { return false; }
const std::string& VideoDecoder::lastError() const noexcept { return m_lastError; }
int64_t VideoDecoder::secondsToFrame(double) const noexcept { return 0; }
double VideoDecoder::frameToSeconds(int64_t) const noexcept { return 0.0; }
double VideoDecoder::ptsToSeconds(int64_t) const noexcept { return 0.0; }

void prewarmHardwareDecoders() {}
void shutdownHardwareDecoders() noexcept {}

std::optional<PlanarFormat> planarYuv(int) noexcept { return std::nullopt; }

} // namespace rt
#endif // ROUNDTABLE_HAS_FFMPEG