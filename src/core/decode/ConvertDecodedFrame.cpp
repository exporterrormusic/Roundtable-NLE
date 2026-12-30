/*
 * ConvertDecodedFrame.cpp — shared CPU decoded-frame → BGRA conversion core.
 * See ConvertDecodedFrame.h for the contract and the list of callers.
 */

#include "decode/ConvertDecodedFrame.h"
#include "PathUtils.h"

#include "cache/FrameCache.h"     // CachedFrame
#include "decode/PixelOps.h"      // clearTransparentPixelRGB + chromaKeyInPlace
#include "decode/ThreadedSws.h"
#include "playback/MediaPool.h"      // PixelBufferPool
#include "decode/VideoDecoder.h"   // DecodedFrame, VideoStreamInfo

#include <algorithm>
#include <cctype>
#include <cstring>

#ifdef ROUNDTABLE_HAS_FFMPEG
extern "C" {
#include <libswscale/swscale.h>
}
#endif

namespace rt {

bool isGreenScreenMediaPath(const std::filesystem::path& sourceFile)
{
    auto uppercase = [](std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::toupper(c));
                       });
        return value;
    };

    const std::string filename = uppercase(pathToUtf8(sourceFile.filename()));
    if (filename.find("GREEN") != std::string::npos)
        return true;

    for (const auto& component : sourceFile) {
        if (uppercase(pathToUtf8(component)) == "H264_GREEN")
            return true;
    }
    return false;
}

#ifdef ROUNDTABLE_HAS_FFMPEG

int resolveDecodedAvFormat(const DecodedFrame& decoded)
{
    if (decoded.rawFormat >= 0)
        return decoded.rawFormat;
    switch (decoded.format) {
        case PixelFormat::YUV420P: return AV_PIX_FMT_YUV420P;
        case PixelFormat::NV12:    return AV_PIX_FMT_NV12;
        case PixelFormat::BGRA:    return AV_PIX_FMT_BGRA;
        case PixelFormat::RGBA:    return AV_PIX_FMT_RGBA;
        default:                   return AV_PIX_FMT_YUV420P;
    }
}

namespace {

/// Acquire the pixel buffer: recycling pool when available, plain resize
/// otherwise (the pool path is used by the high-churn prefetch workers).
void acquirePixels(CachedFrame& cached, PixelBufferPool* pool, size_t bytes)
{
    if (pool)
        cached.pixels = pool->acquire(bytes);
    else
        cached.pixels.resize(bytes);
}

/// The scaler that comes closest to what the GPU makes of the same picture
/// (shaders/yuv_to_rgb.glsl), as the frame cache mixes the two. swscale's quick
/// modes take a third of the time, but edges come out in visibly other colours.
SwsContext* createBgraContext(int srcW, int srcH, int srcFmt, int dstW, int dstH,
                              int threads)
{
    constexpr int kExact = SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND;
    if (dstW < srcW || dstH < srcH)
        return createSwsContext(srcW, srcH, srcFmt, dstW, dstH, AV_PIX_FMT_BGRA,
                                SWS_AREA | kExact, threads);
    // Approximate the GPU's linear chroma sampling with a cubic filter.
    // SWS_BILINEAR shifts 4:2:0 chroma by half a row here. Keep the outer
    // taps small at high-contrast edges (Nv12ConverterTest's patchwork).
    constexpr double kLinear[2] = {0.45, 0.22};
    return createSwsContext(srcW, srcH, srcFmt, dstW, dstH, AV_PIX_FMT_BGRA,
                            SWS_BICUBIC | kExact, threads, kLinear);
}

} // namespace

bool convertDecodedToBgra(const DecodedFrame& decoded,
                          int srcFmt,
                          int dstW, int dstH,
                          const VideoStreamInfo& info,
                          const std::filesystem::path& sourceFile,
                          SwsCacheRef sws,
                          PixelBufferPool* pool,
                          CachedFrame& cached,
                          int swsThreads)
{
    const int w = static_cast<int>(decoded.width);
    const int h = static_cast<int>(decoded.height);
    const bool needsResize = (dstW != w || dstH != h);

    if (srcFmt == AV_PIX_FMT_BGRA && !needsResize) {
        // ── Already BGRA at target size — direct row copy ───────────────
        const size_t srcStride = static_cast<size_t>(decoded.linesize[0]);
        cached.width  = static_cast<uint32_t>(w);
        cached.height = static_cast<uint32_t>(h);
        cached.stride = static_cast<uint32_t>(w) * 4;
        acquirePixels(cached, pool, static_cast<size_t>(w) * h * 4);
        for (int y = 0; y < h; ++y) {
            std::memcpy(cached.pixels.data() + static_cast<size_t>(y) * cached.stride,
                        decoded.data[0] + static_cast<size_t>(y) * srcStride,
                        static_cast<size_t>(w) * 4);
        }
    } else {
        // ── sws_scale → BGRA with cached context ────────────────────────
        SwsContext* ctx = nullptr;
        if (sws.ctx && sws.srcW == w && sws.srcH == h &&
            sws.srcFmt == srcFmt && sws.dstW == dstW && sws.dstH == dstH) {
            ctx = static_cast<SwsContext*>(sws.ctx);
        } else {
            if (sws.ctx) {
                sws_freeContext(static_cast<SwsContext*>(sws.ctx));
                sws.ctx = nullptr;
            }
            ctx = createBgraContext(w, h, srcFmt, dstW, dstH, swsThreads);
            if (ctx) {
                // Per-source colourspace (Phase 4.1).  swscale defaults to
                // BT.601 for everything; instead we derive the matrix + range
                // from the source's tags (resolveColorConversion) so SD/BT.601,
                // full-range JPEG, and BT.2020 content convert correctly rather
                // than all being forced through 709-limited.  The GPU's
                // shaders get the same matrix and range (Nv12Converter), so
                // a clip's frames never mix matrices across the CPU/GPU cache
                // boundary.  dstRange=1 = full-range RGB out (unchanged).
                if (srcFmt != AV_PIX_FMT_BGRA && srcFmt != AV_PIX_FMT_RGBA) {
                    const ColorConversion cc = resolveColorConversion(info);
                    int swsCs = SWS_CS_ITU709;
                    switch (cc.matrix) {
                        case ColorMatrix::BT601:  swsCs = SWS_CS_ITU601;  break;
                        case ColorMatrix::BT2020: swsCs = SWS_CS_BT2020;  break;
                        default:                  swsCs = SWS_CS_ITU709;  break;
                    }
                    const int* t = sws_getCoefficients(swsCs);
                    sws_setColorspaceDetails(ctx, t, /*srcRange=*/cc.fullRange ? 1 : 0,
                                             t, /*dstRange=*/1,
                                             0, 1 << 16, 1 << 16);
                }
                sws.ctx    = ctx;
                sws.srcW   = w;
                sws.srcH   = h;
                sws.srcFmt = srcFmt;
                sws.dstW   = dstW;
                sws.dstH   = dstH;
            }
        }
        if (!ctx)
            return false;   // caller decides: log / skip frame / drop

        cached.width  = static_cast<uint32_t>(dstW);
        cached.height = static_cast<uint32_t>(dstH);
        cached.stride = static_cast<uint32_t>(dstW) * 4;
        // swscale writes the FINAL destination row in chunks of up to 64
        // bytes (SIMD store width), so a row narrower than that overruns an
        // exact-fit allocation (measured: dstW < 16 → up to 44 B past the
        // end). Unreachable at current resolution tiers, but one tier-clamp
        // change away — pad so the tail chunk always lands in-bounds.
        const size_t rowBytes = static_cast<size_t>(dstW) * 4;
        acquirePixels(cached, pool,
                      static_cast<size_t>(dstW) * dstH * 4
                          + (rowBytes < 64 ? 64 - rowBytes : 0));

        uint8_t* dstData[1] = { cached.pixels.data() };
        int dstLinesize[1]  = { static_cast<int>(cached.stride) };
        swsScaleWhole(ctx, decoded.data, decoded.linesize, w, h, srcFmt,
                      dstData, dstLinesize, dstW, dstH, AV_PIX_FMT_BGRA);
    }

    // ── Clear transparent-pixel RGB for native-alpha video ──────────────
    // sws_scale produces straight-alpha BGRA; transparent pixels may carry
    // non-zero RGB that GPU linear filtering would bleed into visible
    // edges.  Skipped for packed-alpha sources: their alpha lives in a
    // separate tile region, so clearing on A=0 would nuke real color.
    if (info.hasAlpha && !info.packedAlpha && !cached.pixels.empty()) {
        clearTransparentPixelRGB(cached.pixels.data(),
                                 cached.pixels.size() / 4);
    }

    // ── Chroma-key green-screen media (#18FF00) ──────────────────────────
    // AnimationVideoCache identifies generated green-screen media by its
    // H264_Green directory; legacy imports used a GREEN filename suffix.
    if (!cached.pixels.empty() && isGreenScreenMediaPath(sourceFile))
        chromaKeyInPlace(cached.pixels.data(), cached.pixels.size() / 4);

    return true;
}

#endif // ROUNDTABLE_HAS_FFMPEG

} // namespace rt
