/*
 * VideoDecoderInit.cpp — Open/close and decoder initialization for VideoDecoder.
 * Extracted from VideoDecoder.cpp for maintainability.
 */

#ifdef ROUNDTABLE_HAS_FFMPEG

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/display.h>   // av_display_rotation_get (portrait footage)
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include "decode/PlanarFormat.h"
#include "decode/VideoDecoder.h"
#include "PresentationTime.h"
#include "PathUtils.h"
#include "decode/SharedFileIO.h"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <limits>
#include <mutex>
#include <new>
#include <set>

#ifdef _WIN32
  #include <io.h>
  #include <fcntl.h>
  #include <windows.h>
#endif

namespace rt {

// ── Shared-mode file open (the source-file un-locking machinery) ────────
//
// FFmpeg's default file: protocol opens with the platform-default sharing
// mode. On Windows that DENIES other processes write/delete while we have
// the handle open — which we do for as long as the decoder is cached in
// MediaPool. The user can't replace a .png in Explorer or delete a
// finished .mp4 because of us. Premiere keeps the lock cooperative; we
// match that by opening the file ourselves with FILE_SHARE_READ |
// FILE_SHARE_WRITE | FILE_SHARE_DELETE and feeding FFmpeg the bytes via a
// custom AVIOContext. On POSIX, fopen() doesn't take exclusive locks at
// all — the call here collapses to a plain fopen and is a no-op.


// ── Shared hardware-decoder device contexts (UPGRADE_PLAN item 3) ───────
//
// First-ever call to av_hwdevice_ctx_create() for a given device type
// pays a 100-200 ms cold-init cost (driver DLL load + CUcontext create
// + NVDEC engine probe).  We pay it once at app launch and hand every
// subsequent VideoDecoder a ref to the same AVBufferRef* instead of
// re-creating per file.  This collapses MediaPool::preOpenVideoMedia()
// timings — the first character clip used to log [RESOLVE-SLOW] at
// ~192 ms, dominated by this init.
//
// Lifetimes:
//   - Created by prewarmHardwareDecoders() (called from App::init after
//     GpuContext::init).
//   - Refcounted via av_buffer_ref() per decoder open.
//   - Released by shutdownHardwareDecoders() before FFmpeg / GpuContext
//     teardown.  Outstanding decoder refs keep the underlying handle
//     alive until they close, so the order shutdown → MediaPool reset
//     is safe.
namespace {

struct MemoryAvioSource {
    std::vector<std::uint8_t> bytes;
    std::size_t position{0};
};

int memoryAvioRead(void* opaque, std::uint8_t* buf, int bufSize)
{
    auto* source = static_cast<MemoryAvioSource*>(opaque);
    if (!source || bufSize <= 0 || source->position >= source->bytes.size())
        return AVERROR_EOF;
    const std::size_t count = std::min<std::size_t>(
        static_cast<std::size_t>(bufSize),
        source->bytes.size() - source->position);
    std::memcpy(buf, source->bytes.data() + source->position, count);
    source->position += count;
    return static_cast<int>(count);
}

std::int64_t memoryAvioSeek(void* opaque, std::int64_t offset, int whence)
{
    auto* source = static_cast<MemoryAvioSource*>(opaque);
    if (!source) return AVERROR(EINVAL);
    if (whence == AVSEEK_SIZE)
        return static_cast<std::int64_t>(source->bytes.size());

    std::int64_t base = 0;
    switch (whence & ~AVSEEK_FORCE) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = static_cast<std::int64_t>(source->position); break;
    case SEEK_END: base = static_cast<std::int64_t>(source->bytes.size()); break;
    default: return AVERROR(EINVAL);
    }
    if (offset >= 0) {
        if (offset > std::numeric_limits<std::int64_t>::max() - base)
            return AVERROR(EINVAL);
    } else if (offset < -base) {
        return AVERROR(EINVAL);
    }
    const std::int64_t next = base + offset;
    if (next < 0 || static_cast<std::uint64_t>(next) > source->bytes.size())
        return AVERROR(EINVAL);
    source->position = static_cast<std::size_t>(next);
    return next;
}

bool shouldSnapshotStillImage(const std::filesystem::path& path)
{
    std::string ext = pathToUtf8(path.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // GIF is intentionally absent: it can be animated and needs streaming.
    static const std::set<std::string> kStillExtensions = {
        ".png", ".jpg", ".jpeg", ".bmp", ".tga", ".webp",
        ".tif", ".tiff", ".exr", ".dpx", ".hdr", ".psd"
    };
    return kStillExtensions.count(ext) != 0;
}

std::mutex   s_hwCtxMtx;
AVBufferRef* s_cudaHwDeviceCtx{nullptr};
AVBufferRef* s_d3d11HwDeviceCtx{nullptr};
AVBufferRef* s_qsvHwDeviceCtx{nullptr};
bool         s_prewarmDone{false};

[[nodiscard]] AVBufferRef** sharedHwCtxSlot(AVHWDeviceType type) noexcept
{
    switch (type) {
    case AV_HWDEVICE_TYPE_CUDA:    return &s_cudaHwDeviceCtx;
    case AV_HWDEVICE_TYPE_D3D11VA: return &s_d3d11HwDeviceCtx;
    case AV_HWDEVICE_TYPE_QSV:     return &s_qsvHwDeviceCtx;
    default:                       return nullptr;
    }
}

[[nodiscard]] const char* hwTypeName(AVHWDeviceType type) noexcept
{
    const char* n = av_hwdevice_get_type_name(type);
    return n ? n : "unknown";
}

/// Create the shared hw device ctx for `type` if it isn't cached yet.
/// Returns the cached pointer, or nullptr on failure.  Mutex must be
/// held by the caller.
AVBufferRef* ensureSharedHwCtx_locked(AVHWDeviceType type)
{
    AVBufferRef** slot = sharedHwCtxSlot(type);
    if (!slot) return nullptr;
    if (*slot) return *slot;

    using namespace std::chrono;
    const auto t0 = steady_clock::now();
    AVBufferRef* ctx = nullptr;
    int ret = av_hwdevice_ctx_create(&ctx, type, nullptr, nullptr, 0);
    const auto ms = duration<double, std::milli>(steady_clock::now() - t0).count();
    if (ret < 0 || !ctx) {
        char err[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, err, sizeof(err));
        spdlog::info("[HW-PREWARM] {} create failed ({:.0f} ms): {}",
                     hwTypeName(type), ms, err);
        return nullptr;
    }
    *slot = ctx;
    spdlog::warn("[HW-PREWARM] {} hw_device_ctx ready in {:.0f} ms (shared)",
                 hwTypeName(type), ms);
    return ctx;
}

} // namespace

void prewarmHardwareDecoders()
{
    std::lock_guard lock(s_hwCtxMtx);
    if (s_prewarmDone) return;
    s_prewarmDone = true;

    // CUDA is the primary hardware path on NVIDIA GPUs and the one that
    // costs the most at cold-open.  Pre-create it eagerly.  D3D11VA and
    // QSV are created on demand the first time initHardwareDecoder()
    // asks for them — they are cheaper to create and would slow down
    // app launch if we always paid for them up front.
    if (forceSoftwareDecode()) {
        spdlog::info("[HW-PREWARM] skipped — force-software-decode is on");
        return;
    }
    ensureSharedHwCtx_locked(AV_HWDEVICE_TYPE_CUDA);
}

void shutdownHardwareDecoders() noexcept
{
    std::lock_guard lock(s_hwCtxMtx);
    auto drop = [](AVBufferRef** slot) {
        if (slot && *slot) {
            av_buffer_unref(slot);
            *slot = nullptr;
        }
    };
    drop(&s_cudaHwDeviceCtx);
    drop(&s_d3d11HwDeviceCtx);
    drop(&s_qsvHwDeviceCtx);
    s_prewarmDone = false;
}

// ── Helpers ─────────────────────────────────────────────────────────────────

static AVPixelFormat getHwFormat(AVCodecContext* /*ctx*/,
                                  const enum AVPixelFormat* pixFmts)
{
    for (const AVPixelFormat* p = pixFmts; *p != AV_PIX_FMT_NONE; ++p)
    {
        if (*p == AV_PIX_FMT_CUDA || *p == AV_PIX_FMT_D3D11 || *p == AV_PIX_FMT_QSV)
            return *p;
    }
    // No hardware format offered (or the GPU rejected it and FFmpeg asks
    // again without it): decode in software rather than fail. Frames are
    // classified per frame (fillFrameInfo), so the CPU path takes them.
    for (const AVPixelFormat* p = pixFmts; *p != AV_PIX_FMT_NONE; ++p)
    {
        const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(*p);
        if (d && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL))
            return *p;
    }
    return AV_PIX_FMT_NONE;
}

// ── Open ────────────────────────────────────────────────────────────────────

bool VideoDecoder::open(const std::filesystem::path& path, bool forceSoftware,
                        int maxThreads, bool sliceOnlyThreading)
{
    std::lock_guard lock(m_mutex);
    close();
    m_maxThreads = maxThreads;
    m_sliceOnlyThreading = sliceOnlyThreading;
    m_path = path;
    m_forceSoftware = forceSoftware;

    if (!m_frame || !m_hwFrame || !m_packet) {
        m_lastError = "Internal frame/packet allocation failed";
        spdlog::error("VideoDecoder: {}", m_lastError);
        return false;
    }

    std::string pathStr = pathToUtf8(path);

    // A still image is snapshotted and its source handle is closed before
    // FFmpeg probes it. Some editors and Explorer overwrite via an exclusive
    // replace, which can be blocked even by a cooperative handle retained in
    // a decoder cache. Videos remain streaming through a fully-shared handle.
    void* ioOpaque = nullptr;
    int (*ioRead)(void*, std::uint8_t*, int) = &sharedAvioRead;
    std::int64_t (*ioSeek)(void*, std::int64_t, int) = &sharedAvioSeek;
    if (shouldSnapshotStillImage(path)) {
        auto memory = std::make_unique<MemoryAvioSource>();
        if (!readSharedFileBytes(path, memory->bytes, "VideoDecoder")) {
            m_lastError = "Cannot snapshot still image: " + pathStr;
            spdlog::error("VideoDecoder: {}", m_lastError);
            return false;
        }
        ioOpaque = memory.get();
        ioRead = &memoryAvioRead;
        ioSeek = &memoryAvioSeek;
        m_avioMemory = memory.release();
        spdlog::debug("VideoDecoder: memory-backed still '{}' ({} bytes, source handle closed)",
                      pathStr,
                      static_cast<MemoryAvioSource*>(m_avioMemory)->bytes.size());
    } else {
        SharedFileHandle sh = openSharedReadHandle(path, "VideoDecoder");
        if (!sh) {
            m_lastError = "Cannot open file (shared mode): " + pathStr;
            spdlog::error("VideoDecoder: {}", m_lastError);
            return false;
        }
        m_avioFile = static_cast<void*>(sh);
        ioOpaque = static_cast<void*>(sh);
        spdlog::debug("VideoDecoder: shared-mode stream '{}' (FILE_SHARE_READ|WRITE|DELETE, raw HANDLE)",
                      pathStr);
    }

    auto* buf = static_cast<uint8_t*>(av_malloc(kSharedAvioBufSize));
    if (!buf) {
        m_lastError = "av_malloc(AVIO buffer) failed";
        spdlog::error("VideoDecoder: {}", m_lastError);
        close();
        return false;
    }
    m_avioCtx = avio_alloc_context(buf, kSharedAvioBufSize,
                                   /*write_flag=*/0,
                                   /*opaque=*/ioOpaque,
                                   ioRead,
                                   /*write_packet=*/nullptr,
                                   ioSeek);
    if (!m_avioCtx) {
        av_free(buf);
        m_lastError = "avio_alloc_context failed";
        spdlog::error("VideoDecoder: {}", m_lastError);
        close();
        return false;
    }

    m_fmtCtx = avformat_alloc_context();
    if (!m_fmtCtx) {
        av_freep(&m_avioCtx->buffer);
        avio_context_free(&m_avioCtx);
        m_lastError = "avformat_alloc_context failed";
        spdlog::error("VideoDecoder: {}", m_lastError);
        close();
        return false;
    }
    m_fmtCtx->pb    = m_avioCtx;
    m_fmtCtx->flags |= AVFMT_FLAG_CUSTOM_IO;

    // Open container. m_fmtCtx->pb is set so FFmpeg uses our AVIO callbacks
    // exclusively — the filename is only used as a hint for format probing
    // (init_input early-returns after av_probe_input_buffer2 when pb is set,
    // never calling io_open). FFmpeg therefore opens ZERO file handles of
    // its own. The HANDLE we hold is the only one for this decoder.
    int ret = avformat_open_input(&m_fmtCtx, pathStr.c_str(), nullptr, nullptr);
    if (ret < 0)
    {
        char err[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, err, sizeof(err));
        m_lastError = "Cannot open file: " + std::string(err);
        spdlog::error("VideoDecoder: {}", m_lastError);
        // avformat_open_input frees m_fmtCtx on failure; the AVIOContext
        // and its backing source still need cleanup.
        close();
        return false;
    }

    // Read stream info
    ret = avformat_find_stream_info(m_fmtCtx, nullptr);
    if (ret < 0)
    {
        m_lastError = "Cannot find stream info";
        spdlog::error("VideoDecoder: {}", m_lastError);
        close();
        return false;
    }

    // Find video stream
    m_info.videoStreamIndex = -1;
    m_info.audioStreamIndex = -1;
    for (unsigned i = 0; i < m_fmtCtx->nb_streams; ++i)
    {
        if (m_fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO
            && m_info.videoStreamIndex < 0)
        {
            m_info.videoStreamIndex = static_cast<int>(i);
        }
        else if (m_fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO
                 && m_info.audioStreamIndex < 0)
        {
            m_info.audioStreamIndex = static_cast<int>(i);
            m_info.hasAudio = true;
        }
    }

    if (m_info.videoStreamIndex < 0)
    {
        // Audio-only file: populate what we can from the audio stream
        if (m_info.audioStreamIndex >= 0) {
            AVStream* as = m_fmtCtx->streams[m_info.audioStreamIndex];
            if (m_fmtCtx->duration > 0)
                m_info.duration = static_cast<double>(m_fmtCtx->duration) / AV_TIME_BASE;
            else if (as->duration > 0)
                m_info.duration = static_cast<double>(as->duration) * av_q2d(as->time_base);
            m_info.containerFormat = m_fmtCtx->iformat->name;
            m_audioOnly = true;
            m_isOpen = true;
            spdlog::info("VideoDecoder: audio-only file '{}' ({:.1f}s)",
                         pathStr, m_info.duration);
            return true;
        }
        m_lastError = "No video stream found";
        spdlog::error("VideoDecoder: {}", m_lastError);
        close();
        return false;
    }

    // Extract stream info
    AVStream* vs = m_fmtCtx->streams[m_info.videoStreamIndex];
    AVCodecParameters* codecpar = vs->codecpar;

    m_info.width = static_cast<uint32_t>(codecpar->width);
    m_info.height = static_cast<uint32_t>(codecpar->height);
    m_info.timebaseNum = vs->time_base.num;
    m_info.timebaseDen = vs->time_base.den;
    m_info.bitrate = codecpar->bit_rate;

    if (vs->avg_frame_rate.den > 0)
        m_info.fps = av_q2d(vs->avg_frame_rate);
    else if (vs->r_frame_rate.den > 0)
        m_info.fps = av_q2d(vs->r_frame_rate);
    else
        m_info.fps = 30.0;

    // VFR detection
    if (vs->avg_frame_rate.den > 0 && vs->r_frame_rate.den > 0) {
        const double avgFps  = av_q2d(vs->avg_frame_rate);
        const double realFps = av_q2d(vs->r_frame_rate);
        if (realFps > 0.0 && std::abs(avgFps - realFps) / realFps > 0.05) {
            m_info.isVFR = true;
            spdlog::warn("VideoDecoder: VFR detected — avg={:.2f} real={:.2f} ({})",
                         avgFps, realFps, pathStr);
        }
    }

    if (m_fmtCtx->duration > 0)
        m_info.duration = static_cast<double>(m_fmtCtx->duration) / AV_TIME_BASE;
    else if (vs->duration > 0)
        m_info.duration = static_cast<double>(vs->duration) * av_q2d(vs->time_base);

    if (vs->nb_frames > 0)
        m_info.frameCount = vs->nb_frames;
    else
        m_info.frameCount = static_cast<int64_t>(m_info.duration * m_info.fps);
    m_info.containerFormat = m_fmtCtx->iformat->name;

    studio2::restoreIndexedRate(vs,m_info);
    if (const int64_t origin = studio2::pictureOrigin(m_fmtCtx, m_info); origin > 0)
        m_info.originFrames = std::llround(static_cast<double>(origin) * av_q2d(vs->time_base) * m_info.fps);
    // Keyframe positions from the container index (MP4 stss, MKV cues),
    // already in memory after open.  MP4 index timestamps are decode times;
    // in a B-frame stream a keyframe is shown later than that, by
    // keyframeShowDelay().  Skipped where it can't help: VFR (frame numbers
    // aren't times), intra-only (every frame is a keyframe).
    m_info.keyframes.reset();
    bool everyPictureIsKey = false;
    if (!m_info.isVFR && m_info.fps > 0.0) {
        const int entries = avformat_index_get_entries_count(vs);
        std::vector<int64_t> keyFrames;
        keyFrames.reserve(static_cast<size_t>(std::max(0, entries / 8)));
        const double tb = av_q2d(vs->time_base);
        for (int i = 0; i < entries; ++i) {
            const AVIndexEntry* e = avformat_index_get_entry(vs, i);
            if (!e || !(e->flags & AVINDEX_KEYFRAME) ||
                e->timestamp == AV_NOPTS_VALUE)
                continue;
            const int64_t frame = std::llround(
                (static_cast<double>(e->timestamp)-studio2::pictureOrigin(m_fmtCtx,m_info)) * tb * m_info.fps);
            keyFrames.push_back(frame);
        }
        if (keyFrames.size() >= 2 &&
            keyFrames.size() * 2 < static_cast<size_t>(std::max(1, entries))) {
            const int64_t delay = keyframeShowDelay();
            const int64_t firstDelay =
                std::min<int64_t>(delay, std::max(0, codecpar->video_delay));
            for (size_t i = 0; i < keyFrames.size(); ++i)
                keyFrames[i] = std::max<int64_t>(
                    0, keyFrames[i] + (i == 0 ? firstDelay : delay));
            // A short final GOP may have fewer B-frames than the ones we
            // probed. Its presentation delay cannot put the last keyframe
            // past the last picture. Only trust a declared frame count here,
            // since a count estimated from the duration can be too low.
            if (vs->nb_frames > 0)
                keyFrames.back() = std::min(keyFrames.back(), vs->nb_frames - 1);
            m_info.keyframes = std::make_shared<const KeyframeIndex>(
                KeyframeIndex::fromFrames(std::move(keyFrames)));
        } else {
            everyPictureIsKey = entries >= 2 && codecpar->video_delay == 0 &&
                keyFrames.size() == static_cast<size_t>(entries);
        }
    }

    const AVCodec* codec = avcodec_find_decoder(codecpar->codec_id);
    m_info.codecName = codec ? codec->name : "unknown";

    // All-intra: the codec has nothing but keyframes, the stream declares an
    // all-intra profile (camera H.264, also in MXF, which has no index here),
    // or the container marks every picture as a keyframe.
    const AVCodecDescriptor* descriptor = avcodec_descriptor_get(codecpar->codec_id);
    m_info.allIntra = m_info.frameCount > 1 &&
        (everyPictureIsKey ||
         (descriptor && (descriptor->props & AV_CODEC_PROP_INTRA_ONLY)) ||
         (codecpar->codec_id == AV_CODEC_ID_H264 && codecpar->profile > 0 &&
          (codecpar->profile & AV_PROFILE_H264_INTRA)));
    m_info.sliceParallel = codecpar->codec_id == AV_CODEC_ID_PRORES ||
                           codecpar->codec_id == AV_CODEC_ID_DNXHD;

    // ── Colour management metadata (Phase 4.1) ───────────────────────────
    // Translate the source's tagged AVColorSpace / AVColorRange / transfer
    // into rt:: enums so the rest of the pipeline (resolveColorConversion)
    // stays FFmpeg-free.  Untagged values stay Unspecified and resolve via
    // the SD/HD height heuristic at convert time.
    switch (codecpar->color_space) {
        case AVCOL_SPC_BT709:        m_info.colorMatrix = ColorMatrix::BT709;  break;
        case AVCOL_SPC_BT470BG:      // BT.601 625-line (PAL)
        case AVCOL_SPC_SMPTE170M:    m_info.colorMatrix = ColorMatrix::BT601;  break; // BT.601 525-line (NTSC)
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:    m_info.colorMatrix = ColorMatrix::BT2020; break;
        case AVCOL_SPC_UNSPECIFIED:  m_info.colorMatrix = ColorMatrix::Unspecified; break;
        default:                     m_info.colorMatrix = ColorMatrix::Other;  break; // FCC / SMPTE240M / RGB → height heuristic
    }
    switch (codecpar->color_range) {
        case AVCOL_RANGE_MPEG: m_info.colorRange = ColorRange::Limited; break;
        case AVCOL_RANGE_JPEG: m_info.colorRange = ColorRange::Full;    break;
        default:               m_info.colorRange = ColorRange::Unspecified; break;
    }
    // Deprecated yuvj* pixel formats imply full range even when the stream
    // leaves color_range unset (some MJPEG paths).  Belt-and-suspenders so
    // JPEG levels aren't crushed.
    if (m_info.colorRange == ColorRange::Unspecified) {
        switch (codecpar->format) {
            case AV_PIX_FMT_YUVJ420P:
            case AV_PIX_FMT_YUVJ422P:
            case AV_PIX_FMT_YUVJ444P:
            case AV_PIX_FMT_YUVJ440P:
            case AV_PIX_FMT_YUVJ411P:
                m_info.colorRange = ColorRange::Full;
                break;
            default: break;
        }
    }
    switch (codecpar->color_trc) {
        case AVCOL_TRC_SMPTE2084:    m_info.colorTransfer = ColorTransfer::PQ;  break;
        case AVCOL_TRC_ARIB_STD_B67: m_info.colorTransfer = ColorTransfer::HLG; break;
        case AVCOL_TRC_UNSPECIFIED:  m_info.colorTransfer = ColorTransfer::Unspecified; break;
        default:                     m_info.colorTransfer = ColorTransfer::Sdr; break;
    }
    m_info.colorPrimaries = static_cast<int>(codecpar->color_primaries);

    // Source bit depth (Phase 4.2): bits per luma component of the source
    // pixel format.  8 for NV12 / yuv420p, 10 for P010 / HEVC Main10, 12 for
    // ProRes 4444 (yuva444p12le).  Drives 16F GPU convert routing; RGB and
    // unrecognised formats stay at the 8-bit default.
    if (const AVPixFmtDescriptor* depthDesc = av_pix_fmt_desc_get(
            static_cast<AVPixelFormat>(codecpar->format));
        depthDesc && depthDesc->nb_components > 0 && depthDesc->comp[0].depth > 0)
        m_info.bitDepth = depthDesc->comp[0].depth;
    m_info.pixelFormat = codecpar->format;

    // ── Display rotation (portrait phone footage, rotated cameras) ───────
    // FFmpeg 7.x exposes the container's 3×3 display matrix as packet side
    // data on codecpar->coded_side_data.  av_display_rotation_get() returns
    // the COUNTER-clockwise angle that would restore the frame; negate it to
    // get the clockwise rotation to apply for display, then snap to a quarter
    // turn.  Untagged sources keep rotation = 0 (decode behaves as before).
    m_info.rotation = 0;
    if (const AVPacketSideData* dm = av_packet_side_data_get(
            codecpar->coded_side_data, codecpar->nb_coded_side_data,
            AV_PKT_DATA_DISPLAYMATRIX);
        dm && dm->data && dm->size >= 9 * sizeof(int32_t)) {
        const double ccw = av_display_rotation_get(
            reinterpret_cast<const int32_t*>(dm->data));
        m_info.rotation = snapDisplayRotation(-ccw);
        if (m_info.rotation != 0)
            spdlog::info("VideoDecoder: '{}' display rotation {}° (clockwise) — "
                         "detected; not yet auto-corrected on screen (Phase 2)",
                         pathToUtf8(path.filename()), m_info.rotation);
    }

    // Alpha channel detection
    bool hasAlpha = false;
    {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(
            static_cast<AVPixelFormat>(codecpar->format));
        if (desc && (desc->flags & AV_PIX_FMT_FLAG_ALPHA))
            hasAlpha = true;

        AVDictionaryEntry* alphaMode = av_dict_get(vs->metadata, "alpha_mode", nullptr, 0);
        if (alphaMode && std::string(alphaMode->value) == "1")
            hasAlpha = true;

        if (codecpar->codec_id == AV_CODEC_ID_PRORES) {
            uint32_t tag = codecpar->codec_tag;
            if (tag == MKTAG('a','p','4','h') || tag == MKTAG('a','p','4','x'))
                hasAlpha = true;
        }
    }

    m_info.hasAlpha = hasAlpha;

    // Packed-alpha detection
    {
        AVDictionaryEntry* pa = av_dict_get(m_fmtCtx->metadata, "packed_alpha", nullptr, 0);
        if (pa && std::string(pa->value) == "1") {
            m_info.packedAlpha = true;
        }
        if (!m_info.packedAlpha && !hasAlpha &&
            m_info.height > 0 && m_info.width > 0 &&
            m_info.height >= m_info.width * 2 &&
            (codecpar->codec_id == AV_CODEC_ID_HEVC ||
             codecpar->codec_id == AV_CODEC_ID_H264)) {
            m_info.packedAlpha = true;
        }

        // Tile count: the supported packed-alpha layout is 2-tile
        // (top RGB, bottom alpha-as-greyscale). packedTiles feeds the
        // nominal-height calc used by the resolution-tier downscale clamp.
        if (m_info.packedAlpha) {
            m_info.packedTiles = 2;
            spdlog::info("VideoDecoder: '{}' packed-alpha 2-tile ({}x{}, nominal {}x{})",
                         pathToUtf8(path.filename()),
                         m_info.width, m_info.height,
                         m_info.width, m_info.height / 2);
        }
    }

    // Still-image codecs (MJPEG/PNG/BMP/etc.) — force software decode.
    // PNG happens to fall through to software because NVDEC doesn't claim it,
    // but NVDEC reports MJPEG support on Pascal+ and then mis-decodes the
    // single image frame from image2-demuxed JPGs (silent decode failure,
    // empty viewport, "loadThumbnails: failed to decode first frame" in the
    // log). Software MJPEG is fast and correct for a one-shot still anyway.
    auto isStillImageCodec = [](AVCodecID id) {
        switch (id) {
            case AV_CODEC_ID_MJPEG:
            case AV_CODEC_ID_PNG:
            case AV_CODEC_ID_BMP:
            case AV_CODEC_ID_GIF:
            case AV_CODEC_ID_TIFF:
            case AV_CODEC_ID_WEBP:
            case AV_CODEC_ID_TARGA:
            case AV_CODEC_ID_DDS:
                return true;
            default:
                return false;
        }
    };
    const bool stillImageCodec = isStillImageCodec(codecpar->codec_id);

    // NVDEC chroma/bit-depth limits: it CANNOT decode 4:2:2 (any codec), and
    // for H.264 it's 8-bit 4:2:0 only (no 10-bit, no 4:4:4).  Such streams
    // silently come back BLACK from the hardware decoder with no error — e.g. a
    // Sony A7S II "All-Intra" clip is H.264 High 4:2:2 Intra, yuv422p10le.
    // libavcodec decodes these fine in software, so force that path.
    const bool nvdecUnsupportedFormat = [&]() -> bool {
        const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(
            static_cast<AVPixelFormat>(codecpar->format));
        if (!d || (d->flags & AV_PIX_FMT_FLAG_RGB)) return false;
        const int  bitDepth = d->comp[0].depth;
        const bool is422 = (d->log2_chroma_w == 1 && d->log2_chroma_h == 0);
        const bool is444 = (d->log2_chroma_w == 0 && d->log2_chroma_h == 0);
        if (is422) return true;   // unsupported by NVDEC for every codec
        if (codecpar->codec_id == AV_CODEC_ID_H264 && (bitDepth > 8 || is444))
            return true;          // NVDEC H.264 is 8-bit 4:2:0 only
        return false;
    }();
    if (nvdecUnsupportedFormat)
        spdlog::info("VideoDecoder: '{}' pixel format {} unsupported by NVDEC — "
                     "forcing software decode",
                     pathToUtf8(path.filename()),
                     av_get_pix_fmt_name(static_cast<AVPixelFormat>(codecpar->format)));

    if (hasAlpha || stillImageCodec || nvdecUnsupportedFormat)
    {
        spdlog::debug("VideoDecoder: '{}' has alpha channel — forcing software decode "
                      "(NVDEC drops alpha)", pathToUtf8(path.filename()));

        const char* preferredDecoder = nullptr;
        if (codecpar->codec_id == AV_CODEC_ID_VP9)
            preferredDecoder = "libvpx-vp9";
        else if (codecpar->codec_id == AV_CODEC_ID_VP8)
            preferredDecoder = "libvpx";

        if (!initSoftwareDecoder(preferredDecoder))
        {
            close();
            return false;
        }
    }
    else if (forceSoftware)
    {
        spdlog::debug("VideoDecoder: '{}' force-software (no NVDEC session)",
                      pathToUtf8(path.filename()));
        if (!initSoftwareDecoder())
        {
            close();
            return false;
        }
    }
    else
    {
        if (forceSoftwareDecode()) {
            spdlog::info("VideoDecoder: '{}' — user preference is software-only",
                         pathToUtf8(path.filename()));
            if (!initSoftwareDecoder()) {
                close();
                return false;
            }
            goto done_open;
        }

        bool hardwareReady = initHardwareDecoder(AV_HWDEVICE_TYPE_CUDA);
        // The native AV1 decoder (the one with hardware support) cannot
        // decode in software at all, so a GPU without AV1, or a stream below
        // its minimum size, would fail on every picture. Check one picture
        // now and use libdav1d instead when the hardware refuses.
        if (hardwareReady && codecpar->codec_id == AV_CODEC_ID_AV1 &&
            !hardwareDecodesFirstPicture()) {
            spdlog::info("VideoDecoder: '{}' — GPU cannot decode this AV1 stream, "
                         "using software decode", pathToUtf8(path.filename()));
            avcodec_free_context(&m_codecCtx);
            m_codecCtx = nullptr;
            av_buffer_unref(&m_hwDeviceCtx);
            m_hwDeviceCtx = nullptr;
            m_hwAccel = false;
            if (!initSoftwareDecoder()) {
                close();
                return false;
            }
            goto done_open;
        }
        if (!hardwareReady)
        {
            spdlog::info("VideoDecoder: NVDEC/CUDA not available for codec '{}', trying D3D11VA",
                         m_info.codecName);
            if (!initHardwareDecoder(AV_HWDEVICE_TYPE_D3D11VA))
            {
                spdlog::info("VideoDecoder: D3D11VA not available for codec '{}', trying Intel QSV",
                             m_info.codecName);
                if (!initHardwareDecoder(AV_HWDEVICE_TYPE_QSV))
                {
                    spdlog::info("VideoDecoder: no GPU decoder for codec '{}' — using software decode",
                                 m_info.codecName);
                    if (!initSoftwareDecoder())
                    {
                        close();
                        return false;
                    }
                }
            }
        }
    }
done_open:

    m_isOpen = true;
    m_currentFrame = 0;
    spdlog::info("VideoDecoder: opened '{}' — {}x{} @ {:.2f}fps, {:.1f}s, codec={}, hw={}",
                 pathToUtf8(path.filename()), m_info.width, m_info.height,
                 m_info.fps, m_info.duration, m_info.codecName,
                 m_hwAccel ? "GPU-accelerated" : "software");
    // Colour decision (Phase 4.1): observable in the log so a wrong-colour
    // report can be traced to the matrix/range chosen.  Warn only for HDR,
    // which looks flat because nothing tone-maps it.  RGB sources (PNG/BMP/
    // rgba/gbrp/...) take the BGRA/RGBA passthrough where the YUV
    // matrix/range never applies, so the decision is moot for them.
    {
        const ColorConversion cc = resolveColorConversion(m_info);
        const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(
            static_cast<AVPixelFormat>(codecpar->format));
        const bool srcIsRgb = d && (d->flags & AV_PIX_FMT_FLAG_RGB);
        const char* mtx = (cc.matrix == ColorMatrix::BT601)  ? "BT.601"
                        : (cc.matrix == ColorMatrix::BT2020) ? "BT.2020"
                        :                                       "BT.709";
        if (srcIsRgb) {
            spdlog::debug("VideoDecoder: '{}' colour RGB passthrough",
                          pathToUtf8(path.filename()));
        } else {
            spdlog::log(cc.isHdr ? spdlog::level::warn : spdlog::level::debug,
                        "VideoDecoder: '{}' colour {} {}{}",
                        pathToUtf8(path.filename()), mtx,
                        cc.fullRange ? "full" : "limited",
                        cc.isHdr ? " HDR (no tone-map yet)" : " SDR");
        }
    }
    return true;
}

// ── Close ───────────────────────────────────────────────────────────────────

void VideoDecoder::close()
{
    finishDecodeAhead();
    m_isOpen = false;
    m_hwAccel = false;
    m_currentFrame = 0;
    // Before the codec goes: a parked hardware picture references its pool.
    if (m_pendingFrame) av_frame_unref(m_pendingFrame);
    m_hasPendingFrame = false;
    if (m_heldPacket) av_packet_unref(m_heldPacket);
    m_hasHeldPacket = false;

    if (m_codecCtx)
    {
        avcodec_free_context(&m_codecCtx);
        m_codecCtx = nullptr;
    }
    if (m_fmtCtx)
    {
        avformat_close_input(&m_fmtCtx);
        m_fmtCtx = nullptr;
    }
    // Tear down the custom AVIO + shared FILE handle. With
    // AVFMT_FLAG_CUSTOM_IO set, avformat_close_input does NOT free our
    // AVIOContext or the buffer it owns, so the caller must.
    if (m_avioCtx)
    {
        // av_freep(&m_avioCtx->buffer) — the buffer pointer may have been
        // grown/replaced by FFmpeg during probing, so always free the
        // CURRENT buffer pointer rather than the one we passed in.
        av_freep(&static_cast<AVIOContext*>(m_avioCtx)->buffer);
        AVIOContext* tmp = m_avioCtx;
        avio_context_free(&tmp);
        m_avioCtx = nullptr;
    }
    if (m_avioFile)
    {
        closeSharedHandle(static_cast<SharedFileHandle>(m_avioFile));
        m_avioFile = nullptr;
    }
    if (m_avioMemory)
    {
        delete static_cast<MemoryAvioSource*>(m_avioMemory);
        m_avioMemory = nullptr;
    }
    if (m_hwDeviceCtx)
    {
        av_buffer_unref(&m_hwDeviceCtx);
        m_hwDeviceCtx = nullptr;
    }

    m_info = {};
}

bool VideoDecoder::isOpen() const noexcept
{
    return m_isOpen;
}

const VideoStreamInfo& VideoDecoder::info() const noexcept
{
    return m_info;
}

// ── Hardware decoder init ───────────────────────────────────────────────────

bool VideoDecoder::initHardwareDecoder(int deviceTypeInt)
{
    auto deviceType = static_cast<AVHWDeviceType>(deviceTypeInt);
    AVStream* vs = m_fmtCtx->streams[m_info.videoStreamIndex];
    const AVCodec* codec = avcodec_find_decoder(vs->codecpar->codec_id);
    // FFmpeg prefers libdav1d for AV1, which has no hardware support at all;
    // the native "av1" decoder hands AV1 to NVDEC / D3D11VA / QSV.
    if (vs->codecpar->codec_id == AV_CODEC_ID_AV1) {
        if (const AVCodec* native = avcodec_find_decoder_by_name("av1"))
            codec = native;
    }
    if (!codec) return false;

    // Hardware only when the decoder has a config for this device type.
    // (This used to start from the device's pixel format, so a decoder with
    // no hardware configs — libdav1d — "initialized" as hardware and then
    // decoded in software behind a hardware flag.)
    AVPixelFormat hwPixFmt = AV_PIX_FMT_NONE;
    for (int i = 0;; i++)
    {
        const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i);
        if (!config) break;
        if (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX &&
            config->device_type == deviceType)
        {
            hwPixFmt = config->pix_fmt;
            break;
        }
    }

    if (hwPixFmt == AV_PIX_FMT_NONE)
        return false;

    m_codecCtx = avcodec_alloc_context3(codec);
    if (!m_codecCtx) return false;

    int ret = avcodec_parameters_to_context(m_codecCtx, vs->codecpar);
    if (ret < 0) { avcodec_free_context(&m_codecCtx); return false; }

    m_codecCtx->thread_count = 1;
    m_codecCtx->thread_type = FF_THREAD_SLICE;

    // UPGRADE_PLAN item 3: take a ref to the process-wide shared device
    // context.  This skips the 100-200 ms av_hwdevice_ctx_create() call
    // after the first open for this device type.  The first open of a
    // given type still pays the cost — that's prewarmHardwareDecoders()
    // pulling it onto the app-startup path instead of per-file.
    {
        std::lock_guard lock(s_hwCtxMtx);
        AVBufferRef* shared = ensureSharedHwCtx_locked(deviceType);
        if (!shared) {
            avcodec_free_context(&m_codecCtx);
            return false;
        }
        m_hwDeviceCtx = av_buffer_ref(shared);
        if (!m_hwDeviceCtx) {
            avcodec_free_context(&m_codecCtx);
            return false;
        }
    }

    m_codecCtx->hw_device_ctx = av_buffer_ref(m_hwDeviceCtx);
    m_codecCtx->get_format = getHwFormat;

    ret = avcodec_open2(m_codecCtx, codec, nullptr);
    if (ret < 0)
    {
        avcodec_free_context(&m_codecCtx);
        av_buffer_unref(&m_hwDeviceCtx);
        return false;
    }

    m_hwAccel = true;

    spdlog::info("VideoDecoder: hardware decoder initialized ({})",
                 av_hwdevice_get_type_name(deviceType));
    return true;
}

int64_t VideoDecoder::keyframeShowDelay()
{
    AVStream* vs = m_fmtCtx->streams[m_info.videoStreamIndex];
    int64_t reorder = std::max(0, vs->codecpar->video_delay);
    if (m_info.containerFormat.find("mp4") != std::string::npos &&
        vs->start_time == studio2::pictureOrigin(m_fmtCtx,m_info) && m_info.fps > 0.0) {
        const auto* first = avformat_index_get_entry(vs, 0);
        if (first && (first->flags & AVINDEX_KEYFRAME) &&
            first->timestamp != AV_NOPTS_VALUE && first->timestamp < vs->start_time) {
            const double lead = (double(vs->start_time)-double(first->timestamp)) *
                                av_q2d(vs->time_base) * m_info.fps;
            // Ignore edit-list preroll and non-integral offsets. Actual
            // packet presentation times below still decide the final delay.
            if (lead <= 16.0 && std::abs(lead - std::round(lead)) < 0.05)
                reorder = std::max<int64_t>(reorder, std::llround(lead));
        }
    }
    if (reorder == 0) return 0;

    // Open GOP: pictures shown before a keyframe are stored after it, which
    // delays it further than video_delay. Only the packet says how far, and
    // it can vary, so read the first few and take the longest. (Not the very
    // first: nothing is shown before it.)
    constexpr size_t kProbes = 4;
    std::vector<int64_t> stamps;   // copied: seeking may grow the index
    const int entries = avformat_index_get_entries_count(vs);
    for (int i = 0; i < entries && stamps.size() <= kProbes; ++i) {
        const AVIndexEntry* e = avformat_index_get_entry(vs, i);
        if (e && (e->flags & AVINDEX_KEYFRAME) && e->timestamp != AV_NOPTS_VALUE)
            stamps.push_back(e->timestamp);
    }

    int64_t delay = -1;
    const double perFrame = 1.0 / (m_info.fps * av_q2d(vs->time_base));
    for (size_t k = 1; k < stamps.size(); ++k) {
        // MP4 seeks by a time shifted by the reorder delay; without it the
        // seek lands one keyframe early. Half a frame covers rounding.
        const int64_t target = stamps[k] + std::llround((reorder + 0.5) * perFrame);
        if (av_seek_frame(m_fmtCtx, m_info.videoStreamIndex, target,
                          AVSEEK_FLAG_BACKWARD) < 0)
            break;
        for (int packets = 0; packets < 64; ++packets) {
            if (av_read_frame(m_fmtCtx, m_packet) < 0) break;
            const bool video = m_packet->stream_index == m_info.videoStreamIndex;
            if (video && (m_packet->flags & AV_PKT_FLAG_KEY) &&
                m_packet->pts != AV_NOPTS_VALUE) {
                const int64_t shown = std::llround(
                    static_cast<double>(m_packet->pts - stamps[k]) / perFrame);
                if (shown >= 0 && shown <= 16) delay = std::max(delay, shown);
            }
            av_packet_unref(m_packet);
            if (video) break;
        }
    }
    av_seek_frame(m_fmtCtx, m_info.videoStreamIndex, 0, AVSEEK_FLAG_BACKWARD);
    return delay >= 0 ? delay : reorder;
}

bool VideoDecoder::hardwareDecodesFirstPicture()
{
    bool decoded = false;
    for (int packets = 0; packets < 64 && !decoded; ++packets) {
        if (av_read_frame(m_fmtCtx, m_packet) < 0) break;
        if (m_packet->stream_index != m_info.videoStreamIndex) {
            av_packet_unref(m_packet);
            continue;
        }
        const int sent = avcodec_send_packet(m_codecCtx, m_packet);
        av_packet_unref(m_packet);
        if (sent < 0 && sent != AVERROR(EAGAIN)) break;
        const int got = avcodec_receive_frame(m_codecCtx, m_frame);
        if (got == 0) {
            decoded = true;
            av_frame_unref(m_frame);
        } else if (got != AVERROR(EAGAIN)) {
            break;
        }
    }
    // Back to the start for the first real decode.
    av_seek_frame(m_fmtCtx, m_info.videoStreamIndex, 0, AVSEEK_FLAG_BACKWARD);
    if (decoded) avcodec_flush_buffers(m_codecCtx);
    return decoded;
}

// ── Software decoder init ───────────────────────────────────────────────────

/// AVCodecContext::get_buffer2: puts a planar high-bit-depth picture in one
/// block of the owner's PictureMemory (AVCodecContext::opaque). Anything else,
/// and anything the memory has no room for, gets FFmpeg's own buffers.
static int pictureMemoryBuffer(AVCodecContext* ctx, AVFrame* frame, int flags)
{
    auto* memory = static_cast<PictureMemory*>(ctx->opaque);
    const auto format = static_cast<AVPixelFormat>(frame->format);
    const auto planar = planarYuv(frame->format);
    if (!memory || !planar || planar->bitDepth <= 8)
        return avcodec_default_get_buffer2(ctx, frame, flags);

    // The row lengths FFmpeg itself would use: decoders rely on the padding,
    // and on every plane being widened together.
    int width = frame->width, height = frame->height;
    int align[AV_NUM_DATA_POINTERS]{};
    avcodec_align_dimensions2(ctx, &width, &height, align);
    int linesize[4]{};
    for (bool aligned = false; !aligned;) {
        if (av_image_fill_linesizes(linesize, format, width) < 0)
            return avcodec_default_get_buffer2(ctx, frame, flags);
        width += width & ~(width - 1);
        aligned = true;
        for (int i = 0; i < 4; ++i)
            aligned = aligned && linesize[i] % std::max(1, align[i]) == 0;
    }
    const ptrdiff_t strides[4] = {linesize[0], linesize[1], linesize[2], linesize[3]};
    size_t sizes[4]{};
    if (av_image_fill_plane_sizes(sizes, format, height, strides) < 0)
        return avcodec_default_get_buffer2(ctx, frame, flags);

    constexpr size_t kPlaneAlign = 256;
    constexpr size_t kOverread = 128;   // SIMD code may read past a plane's end
    size_t offsets[4]{}, total = 0;
    for (int i = 0; i < 4; ++i) {
        if (sizes[i] == 0) continue;
        offsets[i] = total;
        total += (sizes[i] + kOverread + kPlaneAlign - 1) & ~(kPlaneAlign - 1);
    }

    std::shared_ptr<uint8_t> block = memory->take(total);
    if (!block) return avcodec_default_get_buffer2(ctx, frame, flags);
    uint8_t* const base = block.get();
    auto* owner = new (std::nothrow) std::shared_ptr<uint8_t>(std::move(block));
    if (!owner) return AVERROR(ENOMEM);
    const auto giveBack = [](void* opaque, uint8_t*) {
        delete static_cast<std::shared_ptr<uint8_t>*>(opaque);
    };
    frame->buf[0] = av_buffer_create(base, total, giveBack, owner, 0);
    if (!frame->buf[0]) {
        delete owner;
        return AVERROR(ENOMEM);
    }
    for (int i = 0; i < 4; ++i) {
        frame->data[i]     = sizes[i] ? base + offsets[i] : nullptr;
        frame->linesize[i] = linesize[i];
    }
    frame->extended_data = frame->data;
    return 0;
}

bool VideoDecoder::initSoftwareDecoder(const char* preferredDecoderName)
{
    AVStream* vs = m_fmtCtx->streams[m_info.videoStreamIndex];

    const AVCodec* codec = nullptr;
    if (preferredDecoderName)
    {
        codec = avcodec_find_decoder_by_name(preferredDecoderName);
        if (codec)
            spdlog::info("VideoDecoder: using preferred decoder '{}'", preferredDecoderName);
        else
            spdlog::warn("VideoDecoder: preferred decoder '{}' not found, using default",
                         preferredDecoderName);
    }
    if (!codec)
        codec = avcodec_find_decoder(vs->codecpar->codec_id);

    if (!codec)
    {
        m_lastError = "No decoder found for codec";
        return false;
    }

    m_codecCtx = avcodec_alloc_context3(codec);
    if (!m_codecCtx) return false;

    int ret = avcodec_parameters_to_context(m_codecCtx, vs->codecpar);
    if (ret < 0)
    {
        avcodec_free_context(&m_codecCtx);
        return false;
    }

    m_codecCtx->thread_count = m_maxThreads;
    if (m_sliceOnlyThreading) {
        m_codecCtx->thread_type = FF_THREAD_SLICE;
    } else {
        m_codecCtx->thread_type = (m_maxThreads > 0)
            ? (FF_THREAD_FRAME | FF_THREAD_SLICE) : FF_THREAD_SLICE;
    }
    if (m_pictureMemory && (codec->capabilities & AV_CODEC_CAP_DR1)) {
        m_codecCtx->opaque      = m_pictureMemory.get();
        m_codecCtx->get_buffer2 = pictureMemoryBuffer;
    }

    ret = avcodec_open2(m_codecCtx, codec, nullptr);
    if (ret < 0)
    {
        char err[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, err, sizeof(err));
        m_lastError = "Cannot open codec: " + std::string(err);
        avcodec_free_context(&m_codecCtx);
        return false;
    }

    m_hwAccel = false;
    return true;
}

} // namespace rt
#endif // ROUNDTABLE_HAS_FFMPEG
