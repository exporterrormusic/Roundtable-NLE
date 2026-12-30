#pragma once
/*
 * RequestTrail.h — which frames has playback gone past, and which will it be
 * past by the time they are decoded?
 *
 * A file that decodes slower than it plays used to fall behind for good:
 * decode-ahead worked through frames whose moment had passed, so every frame it
 * finished came too late and the monitor repeated old ones instead. The trail
 * remembers what playback asked for lately, so that decode-ahead can go
 * straight to a frame that will still be in time.
 *
 * Pure and header-only: unit-tested in tests/gpu/test_decoder.cpp.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace rt {

/// The latest playback requests for frames of one file.
class RequestTrail
{
public:
    using Clock = std::chrono::steady_clock;

    void note(int64_t frame, Clock::time_point now) noexcept
    {
        m_requests[m_next] = {frame, now};
        m_next = (m_next + 1) % m_requests.size();
    }

    /// Playback came by `frame` and has asked for later ones since.
    /// `maxRate` is the fastest it can move through this file, in source frames
    /// per second; a cut inside the file would look far faster.
    [[nodiscard]] bool hasPassed(int64_t frame, Clock::time_point now,
                                 double maxRate) const noexcept
    {
        return isPast(frame, now, std::nullopt, maxRate);
    }

    /// Playback, going on the way it has been, will be past `frame` at
    /// `now + lead`.
    [[nodiscard]] bool willHavePassed(int64_t frame, Clock::time_point now,
                                      Clock::duration lead,
                                      double maxRate) const noexcept
    {
        return isPast(frame, now, now + lead, maxRate);
    }

private:
    struct Request
    {
        int64_t           frame{-1};
        Clock::time_point at{};
    };

    /// No `when`: at the newest request. False whenever it isn't certain:
    /// playback stands still, runs backwards or has only just begun, another
    /// clip of the same file has yet to get to `frame`, or playback never came
    /// by it (it is being warmed up for a cut back to it).
    bool isPast(int64_t frame, Clock::time_point now,
                std::optional<Clock::time_point> when, double maxRate) const noexcept
    {
        // The recent requests in this part of the file, oldest first.
        constexpr auto kMemory = std::chrono::milliseconds(250);
        std::array<Request, kRequests> recent{};
        size_t count = 0;
        for (size_t i = 0; i < kRequests; ++i) {
            const Request& r = m_requests[(m_next + i) % kRequests];
            if (r.frame >= 0 && now - r.at <= kMemory &&
                std::abs(static_cast<double>(r.frame - frame)) <= maxRate)
                recent[count++] = r;
        }
        if (count < 2) return false;
        const Request& first = recent[0];
        const Request& last  = recent[count - 1];
        if (last.frame <= first.frame) return false;

        const double span = seconds(last.at - first.at);
        const double rate = span > 0.0
            ? std::min(maxRate, static_cast<double>(last.frame - first.frame) / span)
            : maxRate;
        const auto moment = when.value_or(last.at);
        bool cameBy = false;
        for (size_t i = 0; i < count; ++i) {
            const double position = static_cast<double>(recent[i].frame) +
                                    rate * seconds(moment - recent[i].at);
            if (position <= static_cast<double>(frame)) return false;
            cameBy = cameBy || recent[i].frame <= frame;
        }
        return cameBy;
    }

    static double seconds(Clock::duration d) noexcept
    {
        return std::chrono::duration<double>(d).count();
    }

    static constexpr size_t kRequests = 16;
    std::array<Request, kRequests> m_requests{};
    size_t                         m_next{0};   ///< the oldest one, replaced next
};

} // namespace rt
