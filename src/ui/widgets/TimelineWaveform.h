#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rt {

// Immutable source-domain peaks, shared across all trims and splits. Groups
// of 16 keep the upper levels below 7% of the base data for long sources.
class TimelineWaveform {
public:
    explicit TimelineWaveform(std::vector<float> peaks)
    {
        m_levels.emplace_back(std::move(peaks));
        while (m_levels.back().size() > kGroup) {
            const auto& previous = m_levels.back();
            std::vector<float> next((previous.size() + kGroup - 1) / kGroup);
            for (size_t i = 0; i < previous.size(); ++i)
                next[i / kGroup] = std::max(next[i / kGroup], previous[i]);
            m_levels.emplace_back(std::move(next));
        }
    }

    [[nodiscard]] size_t size() const noexcept { return m_levels.front().size(); }

    // Match the original half-open maximum exactly: only use a coarser
    // group when the entire group lies within the requested pixel's span.
    [[nodiscard]] float maximum(size_t first, size_t last) const noexcept
    {
        last = std::min(last, size());
        float peak = 0.0f;
        for (const auto& level : m_levels) {
            while (first < last && first % kGroup) peak = std::max(peak, level[first++]);
            while (first < last && last % kGroup) peak = std::max(peak, level[--last]);
            if (first >= last) break;
            if (level.size() <= kGroup) {
                for (; first < last; ++first) peak = std::max(peak, level[first]);
                break;
            }
            first /= kGroup;
            last /= kGroup;
        }
        return peak;
    }

private:
    static constexpr size_t kGroup = 16;
    std::vector<std::vector<float>> m_levels;
};

using TimelinePeaks = std::shared_ptr<const TimelineWaveform>;
using TimelineWaveformCache = std::unordered_map<uint64_t, TimelinePeaks>;

} // namespace rt
