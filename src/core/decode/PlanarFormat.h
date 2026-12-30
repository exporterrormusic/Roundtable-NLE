#pragma once
/*
 * PlanarFormat.h — planar YUV, what FFmpeg's software decoders deliver.
 *
 * A plane each for Y, U and V, and maybe one for alpha. Samples with more than
 * 8 bits (ProRes, DNxHR, 10-bit camera files) are 16-bit little-endian words
 * with the value in the LOW bits. (NV12 and P010, which hardware decoders
 * deliver, are not planar: they interleave their chroma.)
 */

#include <optional>

namespace rt {

struct PlanarFormat
{
    int  bitDepth{0};       ///< 8-16
    int  chromaShiftW{0};   ///< chroma planes are 2^this narrower than luma
    int  chromaShiftH{0};   ///< ... and shorter
    bool hasAlpha{false};
};

/// `avPixelFormat` is an FFmpeg AVPixelFormat (DecodedFrame::rawFormat).
[[nodiscard]] std::optional<PlanarFormat> planarYuv(int avPixelFormat) noexcept;

} // namespace rt
