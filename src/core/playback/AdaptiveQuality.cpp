/*
 * AdaptiveQuality.cpp — see AdaptiveQuality.h.
 */

#include "playback/AdaptiveQuality.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <numeric>
#include <utility>

namespace rt {

namespace {

// Drawing: the average over m_drawMs against the time a frame may take.
constexpr double kSlow       = 1.4;
constexpr double kFast       = 0.6;
constexpr int    kFastFrames = 30;
/// After a change. The averages refill with frames of the new size meanwhile.
constexpr int    kCooldown   = 8;

// Late pictures.
constexpr int kBlockFrames = 48;
constexpr int kLateBlock   = kBlockFrames / 3;
/// After a change: what was decoded ahead has the wrong size.
constexpr int kSettleFrames = 24;
/// The waiting times double every time, up to this many times.
constexpr int kLongest = 8;

// Nothing goes below Quarter: the monitor's 1/8 has no decode size of its own.
int lower(int divisor)  { return divisor <= 1 ? 2 : divisor <= 2 ? 4 : divisor; }
int higher(int divisor) { return divisor >= 4 ? 2 : divisor >= 2 ? 1 : divisor; }

} // namespace

int AdaptiveQuality::next(double drawMs, double budgetMs, bool late, int divisor)
{
    m_quietFrames = late ? 0 : std::min(m_quietFrames + 1, m_quietNeeded);

    int wanted = byDrawing(drawMs, budgetMs, divisor);
    if (wanted != divisor) {
        // The size changes for another reason; what was counted says nothing now.
        m_trialFrom = 0;
        skipFrames(std::max(m_skip, kSettleFrames));
    } else {
        wanted = byLatePictures(late, divisor);
    }
    if (wanted != divisor) {
        m_cooldown   = kCooldown;
        m_fastFrames = 0;
        m_drawNext   = 0;
        m_drawCount  = 0;
    }
    return wanted;
}

int AdaptiveQuality::byDrawing(double drawMs, double budgetMs, int divisor)
{
    m_drawMs[m_drawNext] = drawMs;
    m_drawNext  = (m_drawNext + 1) % m_drawMs.size();
    m_drawCount = std::min(m_drawCount + 1, m_drawMs.size());

    if (budgetMs <= 0.0) return divisor;
    if (m_cooldown > 0) {
        --m_cooldown;
        return divisor;
    }
    // A full window, so that one slow first frame doesn't decide.
    if (m_drawCount < m_drawMs.size()) return divisor;
    const double average = std::accumulate(m_drawMs.begin(), m_drawMs.end(), 0.0) /
                           static_cast<double>(m_drawMs.size());

    if (average > kSlow * budgetMs) {
        m_fastFrames = 0;
        const int down = lower(divisor);
        if (down != divisor)
            spdlog::warn("[ADAPTIVE-TIER] drop {}→{} avg={:.1f}ms budget={:.1f}ms",
                         divisor, down, average, budgetMs);
        return down;
    }
    if (average >= kFast * budgetMs) {
        m_fastFrames = 0;
        return divisor;
    }
    m_fastFrames = std::min(m_fastFrames + 1, kFastFrames);
    const int up = higher(divisor);
    if (m_fastFrames < kFastFrames || up == divisor || !mayRaiseTo(up)) return divisor;

    if (up < m_neededDivisor) {
        // Trying again what was too much for the source files before. The next
        // time that takes longer.
        m_neededDivisor = 0;
        m_quietNeeded   = std::min(m_quietNeeded * 2, kQuietFrames * kLongest);
    }
    spdlog::warn("[ADAPTIVE-TIER] raise {}→{} avg={:.1f}ms budget={:.1f}ms",
                 divisor, up, average, budgetMs);
    return up;
}

bool AdaptiveQuality::mayRaiseTo(int divisor) const noexcept
{
    if (m_trialFrom != 0) return false;
    return divisor >= m_neededDivisor || m_quietFrames >= m_quietNeeded;
}

int AdaptiveQuality::byLatePictures(bool late, int divisor)
{
    if (m_skip > 0) {
        --m_skip;
        return divisor;
    }
    m_blockLate += late ? 1 : 0;
    if (++m_blockFrames < kBlockFrames) return divisor;
    const int lateNow = std::exchange(m_blockLate, 0);
    m_blockFrames = 0;

    if (m_trialFrom != 0) {
        const int from = std::exchange(m_trialFrom, 0);
        if (lateNow * 2 <= m_lateBefore) {
            m_neededDivisor = divisor;
            m_quietFrames   = 0;
            spdlog::warn("[ADAPTIVE-TIER] staying at {}: {} of {} pictures late, {} before",
                         divisor, lateNow, kBlockFrames, m_lateBefore);
            return divisor;
        }
        spdlog::warn("[ADAPTIVE-TIER] back {}→{}: still {} of {} pictures late, {} before",
                     divisor, from, lateNow, kBlockFrames, m_lateBefore);
        skipFrames(m_ignoreNext);
        m_ignoreNext = std::min(m_ignoreNext * 2, kIgnoreFrames * kLongest);
        return from;
    }

    // One late block alone is a cut or the start of playback.
    m_lateBlocks = lateNow >= kLateBlock ? m_lateBlocks + 1 : 0;
    const int down = lower(divisor);
    if (m_lateBlocks < 2 || down == divisor) return divisor;
    spdlog::warn("[ADAPTIVE-TIER] trying {}→{}: {} of {} pictures late",
                 divisor, down, lateNow, kBlockFrames);
    m_trialFrom  = divisor;
    m_lateBefore = lateNow;
    skipFrames(kSettleFrames);
    return down;
}

/// Leave out the next `frames`, and start counting afresh after them.
void AdaptiveQuality::skipFrames(int frames) noexcept
{
    m_skip        = frames;
    m_blockFrames = 0;
    m_blockLate   = 0;
    m_lateBlocks  = 0;
}

} // namespace rt
