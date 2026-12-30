/*
 * Rgba16fPack.cpp — see Rgba16fPack.h.  Pure math, no FFmpeg / no Vulkan.
 */

#include "Rgba16fPack.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace rt {

namespace {

// Clamp helpers.
inline float clampf(float v, float lo, float hi) noexcept
{
    return v < lo ? lo : (v > hi ? hi : v);
}

inline int clampi(int v, int lo, int hi) noexcept
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/// One decoded RGBA pixel (non-linear BT.709 R'G'B', straight alpha), [0,1].
struct Rgba { float r, g, b, a; };

/// Read pixel (x,y) from the RGBA16F source, decoding the four halfs.
inline Rgba rgbaAt(const uint16_t* src, int strideBytes, int x, int y) noexcept
{
    const auto* row = reinterpret_cast<const uint16_t*>(
        reinterpret_cast<const uint8_t*>(src) + static_cast<size_t>(y) * strideBytes);
    const uint16_t* px = row + static_cast<size_t>(x) * 4;
    return { halfToFloat(px[0]), halfToFloat(px[1]),
             halfToFloat(px[2]), halfToFloat(px[3]) };
}

// BT.709 forward (non-linear R'G'B' → Y'CbCr, normalised).  The chroma
// divisors 1.8556 / 1.5748 are EXACTLY the multipliers in the decode shaders,
// so the round-trip is self-consistent.
inline float luma709(const Rgba& p) noexcept
{
    return 0.2126f * p.r + 0.7152f * p.g + 0.0722f * p.b;
}
inline float cb709(const Rgba& p, float y) noexcept { return (p.b - y) / 1.8556f; }
inline float cr709(const Rgba& p, float y) noexcept { return (p.r - y) / 1.5748f; }

// Average RGBA over a [x0,x1)×[y0,y1) block (edge-clamped by the caller).
inline Rgba avgBlock(const uint16_t* src, int strideBytes,
                     int x0, int y0, int x1, int y1) noexcept
{
    Rgba acc{0, 0, 0, 0};
    int n = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            Rgba p = rgbaAt(src, strideBytes, x, y);
            acc.r += p.r; acc.g += p.g; acc.b += p.b; acc.a += p.a;
            ++n;
        }
    const float inv = n > 0 ? 1.0f / static_cast<float>(n) : 0.0f;
    return { acc.r * inv, acc.g * inv, acc.b * inv, acc.a * inv };
}

inline uint16_t* rowPtr(uint16_t* base, int strideBytes, int y) noexcept
{
    return reinterpret_cast<uint16_t*>(
        reinterpret_cast<uint8_t*>(base) + static_cast<size_t>(y) * strideBytes);
}

} // namespace

float halfToFloat(uint16_t h) noexcept
{
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp  = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;

    if (exp == 0x1Fu)                 // Inf / NaN → clamp to 1.0 (never reach quantiser as non-finite)
        return 1.0f;
    if (exp == 0)                     // zero / subnormal → flush to ±0 (subnormals are ≈0 for colour)
        return sign ? -0.0f : 0.0f;

    // Normal: rebias exponent (15 → 127) and widen mantissa (10 → 23 bits).
    const uint32_t bits = sign | ((exp + 112u) << 23) | (mant << 13);
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

uint16_t quantizeY10(float yLuma) noexcept
{
    const float y = clampf(yLuma, 0.0f, 1.0f);
    const int q = static_cast<int>(std::lround(876.0f * y + 64.0f));
    return static_cast<uint16_t>(clampi(q, 64, 940));
}

uint16_t quantizeC10(float chroma) noexcept
{
    const float c = clampf(chroma, -0.5f, 0.5f);
    const int q = static_cast<int>(std::lround(896.0f * c + 512.0f));
    return static_cast<uint16_t>(clampi(q, 64, 960));
}

uint16_t quantizeA10(float alpha) noexcept
{
    const float a = clampf(alpha, 0.0f, 1.0f);
    const int q = static_cast<int>(std::lround(1023.0f * a));
    return static_cast<uint16_t>(clampi(q, 0, 1023));
}

namespace {

#if defined(_M_X64) || defined(__SSE2__)
// Four half words in the low lanes. Match halfToFloat, including its
// handling of subnormal and non-finite input, without requiring F16C.
inline __m128 expandHalf(__m128i h) noexcept
{
    const auto words = _mm_unpacklo_epi16(h, _mm_setzero_si128());
    const auto exp = _mm_and_si128(words, _mm_set1_epi32(0x7c00));
    const auto special = _mm_cmpeq_epi32(exp, _mm_set1_epi32(0x7c00));
    const auto sign = _mm_slli_epi32(_mm_and_si128(words, _mm_set1_epi32(0x8000)), 16);
    const auto value = _mm_add_epi32(_mm_slli_epi32(_mm_and_si128(words,
        _mm_set1_epi32(0x7fff)), 13), _mm_set1_epi32(112 << 23));
    const auto normal = _mm_andnot_si128(_mm_cmpeq_epi32(exp, _mm_setzero_si128()), value);
    return _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(special, _mm_set1_epi32(0x3f800000)),
        _mm_andnot_si128(special, _mm_or_si128(sign, normal))));
}

// All legal codes are positive. Truncate after adding half a code to
// reproduce lround regardless of the thread's rounding mode.
inline __m128i codes(__m128 value, float scale, float offset, float hi) noexcept
{
    auto scaled = _mm_add_ps(_mm_mul_ps(value, _mm_set1_ps(scale)), _mm_set1_ps(offset));
    scaled = _mm_min_ps(_mm_max_ps(scaled, _mm_set1_ps(64.f)), _mm_set1_ps(hi));
    return _mm_cvttps_epi32(_mm_add_ps(scaled, _mm_set1_ps(0.5f)));
}

inline __m128 luma4(__m128 r, __m128 g, __m128 b) noexcept
{
    return _mm_add_ps(_mm_add_ps(_mm_mul_ps(r, _mm_set1_ps(0.2126f)),
                                 _mm_mul_ps(g, _mm_set1_ps(0.7152f))),
                      _mm_mul_ps(b, _mm_set1_ps(0.0722f)));
}

inline __m128 pairs(__m128 a, __m128 b) noexcept
{
    return _mm_mul_ps(_mm_set1_ps(0.5f), _mm_add_ps(
        _mm_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0)),
        _mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1))));
}

// ProRes 422: reuse each decoded RGB sample for both luma and chroma.
// Eight pixels give eight Y values and four independent pairs for Cb/Cr.
void pack422Row(const uint16_t* src, int width, uint16_t* y, uint16_t* u, uint16_t* v)
{
    for (int x = 0; x < width; x += 8) {
        __m128 r[2], g[2], b[2];
        __m128i yy[2];
        for (int i = 0; i < 2; ++i) {
            const auto* p = reinterpret_cast<const __m128i*>(src + 4 * (x + i * 4));
            const auto a = _mm_loadu_si128(p);
            const auto c = _mm_loadu_si128(p + 1);
            const auto even = _mm_unpacklo_epi16(a, c);
            const auto odd = _mm_unpackhi_epi16(a, c);
            const auto rg = _mm_unpacklo_epi16(even, odd);
            r[i] = expandHalf(rg);
            g[i] = expandHalf(_mm_srli_si128(rg, 8));
            b[i] = expandHalf(_mm_unpackhi_epi16(even, odd));
            yy[i] = codes(luma4(r[i], g[i], b[i]), 876.f, 64.f, 940.f);
        }
        _mm_storeu_si128(reinterpret_cast<__m128i*>(y + x), _mm_packs_epi32(yy[0], yy[1]));
        const auto red = pairs(r[0], r[1]);
        const auto blue = pairs(b[0], b[1]);
        const auto luma = luma4(red, pairs(g[0], g[1]), blue);
        const auto cb = _mm_div_ps(_mm_sub_ps(blue, luma), _mm_set1_ps(1.8556f));
        const auto cr = _mm_div_ps(_mm_sub_ps(red, luma), _mm_set1_ps(1.5748f));
        const auto uv = _mm_packs_epi32(codes(cb, 896.f, 512.f, 960.f),
                                        codes(cr, 896.f, 512.f, 960.f));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(u + x / 2), uv);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(v + x / 2), _mm_srli_si128(uv, 8));
    }
}
#endif

/// Pack chroma rows [cy0, cy1) and the luma/alpha rows they cover. Each
/// output sample depends only on its own source pixels, so bands are
/// independent and the result does not depend on how rows are split.
void packBand(const uint16_t* srcRgba16f, int srcStrideBytes,
              int width, int height, PackTarget target, const PackPlanes& dst,
              int subX, int subY, int cy0, int cy1) noexcept
{
    // P010 stores the 10-bit value in the HIGH 10 bits (value << 6); every
    // planar *P10LE format stores it in the LOW 10 bits (value & 0x3FF).
    const bool highBits = (target == PackTarget::P010LE);
    auto storeWord = [highBits](uint16_t q10) noexcept -> uint16_t {
        return highBits ? static_cast<uint16_t>(q10 << 6)
                        : static_cast<uint16_t>(q10 & 0x3FFu);
    };

#if defined(_M_X64) || defined(__SSE2__)
    if (target == PackTarget::YUV422P10LE && width % 8 == 0 && dst.y && dst.u && dst.v) {
        for (int y = cy0; y < cy1; ++y) {
            const auto* src = reinterpret_cast<const uint16_t*>(
                reinterpret_cast<const uint8_t*>(srcRgba16f) + static_cast<size_t>(y) * srcStrideBytes);
            pack422Row(src, width, rowPtr(dst.y, dst.yStride, y),
                       rowPtr(dst.u, dst.uStride, y), rowPtr(dst.v, dst.vStride, y));
        }
        return;
    }
#endif
    const int y0 = cy0 * subY;
    const int y1 = std::min(cy1 * subY, height);

    // ── Luma plane (full resolution for every target) ───────────────────────
    if (dst.y) {
        for (int y = y0; y < y1; ++y) {
            uint16_t* yrow = rowPtr(dst.y, dst.yStride, y);
            for (int x = 0; x < width; ++x) {
                const Rgba p = rgbaAt(srcRgba16f, srcStrideBytes, x, y);
                yrow[x] = storeWord(quantizeY10(luma709(p)));
            }
        }
    }

    // ── Alpha plane (YUVA444P10LE only — full resolution, full range) ────────
    if (target == PackTarget::YUVA444P10LE && dst.a) {
        for (int y = y0; y < y1; ++y) {
            uint16_t* arow = rowPtr(dst.a, dst.aStride, y);
            for (int x = 0; x < width; ++x) {
                const Rgba p = rgbaAt(srcRgba16f, srcStrideBytes, x, y);
                arow[x] = storeWord(quantizeA10(p.a));
            }
        }
    }

    // ── Chroma planes ───────────────────────────────────────────────────────
    const int chromaW = (width + subX - 1) / subX;
    for (int cy = cy0; cy < cy1; ++cy) {
        for (int cx = 0; cx < chromaW; ++cx) {
            // Box-average the source block (edge-clamped) co-sited top-left.
            const int bx0 = cx * subX;
            const int by0 = cy * subY;
            const int bx1 = (bx0 + subX < width)  ? bx0 + subX : width;
            const int by1 = (by0 + subY < height) ? by0 + subY : height;
            const Rgba p = (subX == 1 && subY == 1)
                ? rgbaAt(srcRgba16f, srcStrideBytes, bx0, by0)
                : avgBlock(srcRgba16f, srcStrideBytes, bx0, by0, bx1, by1);
            const float y = luma709(p);
            const uint16_t cbWord = storeWord(quantizeC10(cb709(p, y)));
            const uint16_t crWord = storeWord(quantizeC10(cr709(p, y)));

            if (target == PackTarget::P010LE) {
                // Interleaved CbCr in the single chroma plane: [Cb,Cr] per sample.
                if (dst.u) {
                    uint16_t* urow = rowPtr(dst.u, dst.uStride, cy);
                    urow[cx * 2 + 0] = cbWord;
                    urow[cx * 2 + 1] = crWord;
                }
            } else {
                if (dst.u) rowPtr(dst.u, dst.uStride, cy)[cx] = cbWord;
                if (dst.v) rowPtr(dst.v, dst.vStride, cy)[cx] = crWord;
            }
        }
    }
}

} // namespace

void packRgba16fToYuv(const uint16_t* srcRgba16f, int srcStrideBytes,
                      int width, int height,
                      PackTarget target, const PackPlanes& dst) noexcept
{
    if (!srcRgba16f || width <= 0 || height <= 0) return;

    // Subsample factors per target: 4:2:0 (P010) = 2×2, 4:2:2 = 2×1, 4:4:4 = 1×1.
    int subX = 1, subY = 1;
    switch (target) {
        case PackTarget::P010LE:       subX = 2; subY = 2; break;
        case PackTarget::YUV422P10LE:  subX = 2; subY = 1; break;
        case PackTarget::YUV444P10LE:
        case PackTarget::YUVA444P10LE: subX = 1; subY = 1; break;
    }
    const int chromaH = (height + subY - 1) / subY;

    // Split into row bands across cores: on one core a 4K frame took tens
    // of ms per exported frame. Small frames stay on the calling thread.
    constexpr int kMinRowsPerBand = 64;
    const int cores = static_cast<int>(std::thread::hardware_concurrency());
    const int bands = std::clamp(std::min(cores, chromaH * subY / kMinRowsPerBand), 1, 8);
    if (bands == 1) {
        packBand(srcRgba16f, srcStrideBytes, width, height, target, dst,
                 subX, subY, 0, chromaH);
        return;
    }

    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(bands - 1));
    try {
        for (int band = 1; band < bands; ++band) {
            const int cy0 = chromaH * band / bands;
            const int cy1 = chromaH * (band + 1) / bands;
            workers.emplace_back(packBand, srcRgba16f, srcStrideBytes, width, height,
                                 target, std::cref(dst), subX, subY, cy0, cy1);
        }
    } catch (...) {
        // Could not start a thread: pack the bands that have no worker here.
        for (int band = static_cast<int>(workers.size()) + 1; band < bands; ++band)
            packBand(srcRgba16f, srcStrideBytes, width, height, target, dst, subX, subY,
                     chromaH * band / bands, chromaH * (band + 1) / bands);
    }
    packBand(srcRgba16f, srcStrideBytes, width, height, target, dst,
             subX, subY, 0, chromaH / bands);
    for (auto& worker : workers) worker.join();
}

} // namespace rt
