#pragma once
/*
 * AdaptiveQuality.h — picks the preview quality while "Auto" is on.
 *
 * Quality is what the sequence's size is divided by: 1 = Full, 2 = Half,
 * 4 = Quarter. Two things spoil playback:
 *
 * Drawing takes too long. A smaller picture always helps with that, so the
 * quality follows the average drawing time down and up.
 *
 * Source pictures arrive too late, and their neighbours are shown instead. A
 * smaller picture is quicker to convert and takes less memory but is no
 * quicker to decode, so it may help or not. The quality is lowered on trial:
 * it stays down if that made a difference. If not, it goes back up, and late
 * pictures are left alone for a good while.
 *
 * Not thread-safe: FrameProducer's thread owns it.
 */

#include <array>
#include <cstddef>

namespace rt {

class AdaptiveQuality
{
public:
    /// One played frame, drawn at `divisor`: how long drawing took and may
    /// take, and whether a source picture came too late for it. Returns the
    /// divisor for the frames to come.
    [[nodiscard]] int next(double drawMs, double budgetMs, bool late, int divisor);

    void reset() noexcept { *this = {}; }

private:
    int  byDrawing(double drawMs, double budgetMs, int divisor);
    int  byLatePictures(bool late, int divisor);
    bool mayRaiseTo(int divisor) const noexcept;
    void skipFrames(int frames) noexcept;

    static constexpr int kIgnoreFrames = 3600;
    static constexpr int kQuietFrames  = 300;

    // Drawing
    std::array<double, 8> m_drawMs{};
    size_t m_drawNext{0};
    size_t m_drawCount{0};
    int    m_fastFrames{0};      ///< in a row
    int    m_cooldown{0};        ///< frames until the quality may change again

    // Late pictures, counted in blocks of frames
    int m_skip{0};               ///< frames that don't count
    int m_blockFrames{0};
    int m_blockLate{0};
    int m_lateBlocks{0};         ///< in a row
    int m_trialFrom{0};          ///< the divisor before the trial; 0 = none is running
    int m_lateBefore{0};         ///< late pictures in the block before the trial
    int m_ignoreNext{kIgnoreFrames};  ///< how long to ignore them after the next failed trial
    int m_neededDivisor{0};      ///< what a trial showed the source files to need
    int m_quietFrames{0};        ///< in a row without a late picture
    int m_quietNeeded{kQuietFrames};  ///< that many before going above m_neededDivisor
};

} // namespace rt
