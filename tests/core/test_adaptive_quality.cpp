// AdaptiveQuality: the preview quality picked while "Auto" is on.

#include "playback/AdaptiveQuality.h"

#include <gtest/gtest.h>

namespace rt {
namespace {

constexpr double kBudgetMs = 1000.0 / 60.0;
constexpr double kFast = 0.3 * kBudgetMs;

struct Player
{
    AdaptiveQuality quality;
    int divisor{1};
    int changes{0};

    /// `late(i, divisor)`: does frame i's source picture come too late?
    template <typename Late>
    void play(int frames, double drawMs, Late late)
    {
        for (int i = 0; i < frames; ++i) {
            const int next = quality.next(drawMs, kBudgetMs, late(i, divisor), divisor);
            changes += next != divisor ? 1 : 0;
            divisor = next;
        }
    }
    void play(int frames, double drawMs = kFast)
    {
        play(frames, drawMs, [](int, int) { return false; });
    }
};

TEST(AdaptiveQualityTest, SlowDrawingLowersTheQualityToAQuarterAtMost)
{
    Player player;
    player.play(7, 2.0 * kBudgetMs);
    EXPECT_EQ(player.divisor, 1);   // too soon to tell
    player.play(1, 2.0 * kBudgetMs);
    EXPECT_EQ(player.divisor, 2);
    player.play(200, 2.0 * kBudgetMs);
    EXPECT_EQ(player.divisor, 4);
    EXPECT_EQ(player.changes, 2);
}

TEST(AdaptiveQualityTest, FastDrawingBringsTheQualityBack)
{
    Player player;
    player.divisor = 4;
    player.play(30);
    EXPECT_EQ(player.divisor, 4);
    player.play(170);
    EXPECT_EQ(player.divisor, 1);
    EXPECT_EQ(player.changes, 2);

    player.play(1000, 1.0 * kBudgetMs);   // neither fast nor slow
    EXPECT_EQ(player.divisor, 1);
}

TEST(AdaptiveQualityTest, LatePicturesLowerTheQualityWhereThatHelps)
{
    const auto lateAtFull = [](int i, int divisor) { return divisor == 1 && i % 2 == 0; };
    Player player;
    player.play(95, kFast, lateAtFull);
    EXPECT_EQ(player.divisor, 1);
    player.play(5, kFast, lateAtFull);
    EXPECT_EQ(player.divisor, 2);
    player.play(200, kFast, lateAtFull);
    EXPECT_EQ(player.divisor, 2) << "fast drawing must not undo it";

    // It looks now and then whether Full works by now, more and more rarely.
    int atHalf = 0;
    player.play(6000, kFast, [&](int i, int divisor) {
        atHalf += divisor == 2 ? 1 : 0;
        return lateAtFull(i, divisor);
    });
    EXPECT_GT(atHalf, 5000);

    player.play(6000);
    EXPECT_EQ(player.divisor, 1);
}

TEST(AdaptiveQualityTest, LatePicturesThatASmallerSizeDoesNotHelpLeaveItAlone)
{
    const auto alwaysLate = [](int i, int) { return i % 2 == 0; };
    Player player;
    player.play(200, kFast, alwaysLate);
    EXPECT_EQ(player.divisor, 1);
    EXPECT_EQ(player.changes, 2);   // tried once, and back
    player.play(3400, kFast, alwaysLate);
    EXPECT_EQ(player.changes, 2);
}

TEST(AdaptiveQualityTest, AShortHiccupChangesNothing)
{
    // Twenty late pictures at every cut, a cut every five seconds.
    Player player;
    player.play(6000, kFast, [](int i, int) { return i % 300 < 20; });
    EXPECT_EQ(player.changes, 0);
}

TEST(AdaptiveQualityTest, SlowDrawingAlsoEndsATrial)
{
    const auto alwaysLate = [](int i, int) { return i % 2 == 0; };
    Player player;
    player.play(100, kFast, alwaysLate);
    ASSERT_EQ(player.divisor, 2);
    player.play(50, 2.0 * kBudgetMs, alwaysLate);
    EXPECT_EQ(player.divisor, 4);
    player.play(100, 1.0 * kBudgetMs, alwaysLate);
    EXPECT_EQ(player.divisor, 4) << "the trial must not raise it back to Full";
}

} // namespace
} // namespace rt
