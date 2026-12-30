#pragma once
/*
 * PreviewSize.h — how large a sequence is drawn for the monitors.
 *
 * The playback quality divides the sequence's size. What is larger than 4K
 * after that is brought down to 4K, whichever way round it lies. Width and
 * height used to be limited one by one, which drew a 2160 x 3840 sequence
 * into a 2160 x 2160 square.
 */

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rt {

struct PreviewSize
{
    uint32_t width{0};
    uint32_t height{0};

    bool operator==(const PreviewSize&) const = default;
};

/// `divisor`: 1 = Full, 2 = Half, 4 = Quarter, 8 = Eighth. Keeps the
/// sequence's shape, and is at least 64 x 36.
[[nodiscard]] inline PreviewSize previewSize(uint32_t sequenceWidth,
                                             uint32_t sequenceHeight,
                                             int divisor) noexcept
{
    constexpr double kLongSide = 3840.0, kShortSide = 2160.0;
    constexpr double kMinWidth = 64.0, kMinHeight = 36.0;

    const auto by = static_cast<uint32_t>(std::max(divisor, 1));
    const double w = std::max(sequenceWidth / by, 1u);
    const double h = std::max(sequenceHeight / by, 1u);
    const double shrink = std::min({1.0, kLongSide / std::max(w, h),
                                    kShortSide / std::min(w, h)});
    const double scale = std::max({shrink, kMinWidth / w, kMinHeight / h});
    // The last limits only bite on a sequence too narrow for its shape to fit.
    return {static_cast<uint32_t>(std::lround(std::clamp(w * scale, kMinWidth, kLongSide))),
            static_cast<uint32_t>(std::lround(std::clamp(h * scale, kMinHeight, kLongSide)))};
}

} // namespace rt
