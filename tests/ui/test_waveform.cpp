/*
 * test_waveform.cpp — Unit tests for the timeline waveform mapping and
 * the VUMeter widget.
 *
 * Tests:
 *   TimelineWaveformTest — clip fraction under a scrolled clip
 *
 *   VUMeterTest — Audio level meter widget
 *     - Creation, widget exists with default size
 *     - SetLevel, single channel level
 *     - SetLevels, multi-channel levels
 *     - Reset, resets all levels
 *     - ChannelCount, set and retrieve
 *     - Orientation, set and retrieve
 *     - PeakHold, enable/disable peak hold
 *     - ScaleVisible, show/hide dB scale
 *     - MinDb, set and get min dB
 *     - LinearToDb, conversion check
 *     - DbToLinear, inverse conversion check
 *     - DbToPosition, normalized mapping
 *     - ClipColor, set and get
 *     - PeakHoldColor, set and get
 *     - ClippingSignal, emitted when level >= 1.0
 */

#include "widgets/TimelineTrackWidget.h"
#include "widgets/VUMeter.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QSignalSpy>
#include <QTest>

#include <cmath>
#include <vector>

// ── QApplication fixture ─────────────────────────────────────────────────────

static int    s_argc = 1;
static char   s_arg0[] = "test_waveform";
static char*  s_argv[] = {s_arg0, nullptr};

class WaveformTestEnv : public ::testing::Environment
{
public:
    void SetUp() override
    {
        if (!QApplication::instance())
            m_app = new QApplication(s_argc, s_argv);
    }
    void TearDown() override { /* QApplication leaks intentionally in tests */ }
private:
    QApplication* m_app{nullptr};
};

static auto* const g_env =
    ::testing::AddGlobalTestEnvironment(new WaveformTestEnv);

// ═════════════════════════════════════════════════════════════════════════════
// TimelineWaveformTest
// ═════════════════════════════════════════════════════════════════════════════

TEST(TimelineWaveformTest, ClipFractionUsesUnclippedGeometry)
{
    // A 1000px clip whose left 400px are offscreen starts the viewport at
    // 40% of its audio, not at the beginning of the waveform.
    EXPECT_NEAR(rt::TimelineTrackWidget::waveformClipFractionAtPixel(
                    0.0, -400.0, 1000.0),
                0.4, 1e-9);
    EXPECT_NEAR(rt::TimelineTrackWidget::waveformClipFractionAtPixel(
                    200.0, -400.0, 1000.0),
                0.6, 1e-9);

    // Moving that same clip must shift which source fraction is visible.
    EXPECT_NEAR(rt::TimelineTrackWidget::waveformClipFractionAtPixel(
                    0.0, -300.0, 1000.0),
                0.3, 1e-9);
}

// ═════════════════════════════════════════════════════════════════════════════
// VUMeterTest
// ═════════════════════════════════════════════════════════════════════════════

class VUMeterTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_meter = std::make_unique<rt::VUMeter>();
        m_meter->show();
        QApplication::processEvents();
    }

    void TearDown() override
    {
        m_meter.reset();
    }

    std::unique_ptr<rt::VUMeter> m_meter;
};

TEST_F(VUMeterTest, Creation)
{
    EXPECT_NE(m_meter, nullptr);
    EXPECT_EQ(m_meter->channelCount(), 2);  // Default stereo
}

TEST_F(VUMeterTest, SetLevel)
{
    m_meter->setLevel(0, 0.5f);
    EXPECT_FLOAT_EQ(m_meter->level(0), 0.5f);
    m_meter->setLevel(1, 0.8f);
    EXPECT_FLOAT_EQ(m_meter->level(1), 0.8f);
}

TEST_F(VUMeterTest, SetLevel_outOfRange)
{
    // Invalid channel → no crash
    m_meter->setLevel(-1, 0.5f);
    m_meter->setLevel(99, 0.5f);
    EXPECT_FLOAT_EQ(m_meter->level(-1), 0.0f);
    EXPECT_FLOAT_EQ(m_meter->level(99), 0.0f);
}

TEST_F(VUMeterTest, SetLevels)
{
    m_meter->setLevels({0.3f, 0.7f});
    EXPECT_FLOAT_EQ(m_meter->level(0), 0.3f);
    EXPECT_FLOAT_EQ(m_meter->level(1), 0.7f);
}

TEST_F(VUMeterTest, Reset)
{
    m_meter->setLevels({0.6f, 0.9f});
    m_meter->reset();
    EXPECT_FLOAT_EQ(m_meter->level(0), 0.0f);
    EXPECT_FLOAT_EQ(m_meter->level(1), 0.0f);
}

TEST_F(VUMeterTest, ChannelCount)
{
    m_meter->setChannelCount(4);
    EXPECT_EQ(m_meter->channelCount(), 4);
    // Can set levels for new channels
    m_meter->setLevel(3, 0.4f);
    EXPECT_FLOAT_EQ(m_meter->level(3), 0.4f);
}

TEST_F(VUMeterTest, Orientation)
{
    EXPECT_EQ(m_meter->orientation(), rt::VUMeter::Orientation::Vertical);
    m_meter->setOrientation(rt::VUMeter::Orientation::Horizontal);
    EXPECT_EQ(m_meter->orientation(), rt::VUMeter::Orientation::Horizontal);
}

TEST_F(VUMeterTest, PeakHold)
{
    EXPECT_TRUE(m_meter->isPeakHoldEnabled());
    m_meter->setPeakHoldEnabled(false);
    EXPECT_FALSE(m_meter->isPeakHoldEnabled());
}

TEST_F(VUMeterTest, PeakHoldDecayMs)
{
    m_meter->setPeakHoldDecayMs(2000);
    EXPECT_EQ(m_meter->peakHoldDecayMs(), 2000);
}

TEST_F(VUMeterTest, ScaleVisible)
{
    EXPECT_TRUE(m_meter->isScaleVisible());
    m_meter->setScaleVisible(false);
    EXPECT_FALSE(m_meter->isScaleVisible());
}

TEST_F(VUMeterTest, MinDb)
{
    m_meter->setMinDb(-80.0f);
    EXPECT_FLOAT_EQ(m_meter->minDb(), -80.0f);
}

TEST_F(VUMeterTest, LinearToDb)
{
    // 1.0 → 0 dB
    EXPECT_NEAR(rt::VUMeter::linearToDb(1.0f), 0.0f, 0.01f);
    // 0.5 → ~-6.02 dB
    EXPECT_NEAR(rt::VUMeter::linearToDb(0.5f), -6.02f, 0.1f);
    // 0.0 → very negative
    EXPECT_LT(rt::VUMeter::linearToDb(0.0f), -100.0f);
}

TEST_F(VUMeterTest, DbToLinear)
{
    EXPECT_NEAR(rt::VUMeter::dbToLinear(0.0f), 1.0f, 0.01f);
    EXPECT_NEAR(rt::VUMeter::dbToLinear(-6.0f), 0.501f, 0.01f);
    EXPECT_NEAR(rt::VUMeter::dbToLinear(-20.0f), 0.1f, 0.01f);
}

TEST_F(VUMeterTest, DbToPosition)
{
    // 0 dB → position 1.0 (top)
    EXPECT_NEAR(m_meter->dbToPosition(0.0f), 1.0f, 0.01f);
    // minDb → position 0.0 (bottom)
    EXPECT_NEAR(m_meter->dbToPosition(m_meter->minDb()), 0.0f, 0.01f);
    // -30 dB with default minDb=-60 → position 0.5
    EXPECT_NEAR(m_meter->dbToPosition(-30.0f), 0.5f, 0.01f);
}

TEST_F(VUMeterTest, BackgroundColor)
{
    m_meter->setBackgroundColor(QColor(40, 40, 45));
    EXPECT_EQ(m_meter->backgroundColor(), QColor(40, 40, 45));
}

TEST_F(VUMeterTest, ClipColor)
{
    m_meter->setClipColor(QColor(255, 100, 0));
    EXPECT_EQ(m_meter->clipColor(), QColor(255, 100, 0));
}

TEST_F(VUMeterTest, PeakHoldColor)
{
    m_meter->setPeakHoldColor(QColor(200, 200, 200));
    EXPECT_EQ(m_meter->peakHoldColor(), QColor(200, 200, 200));
}

TEST_F(VUMeterTest, ClippingSignal)
{
    QSignalSpy spy(m_meter.get(), &rt::VUMeter::clipping);
    m_meter->setLevel(0, 1.0f);
    EXPECT_GE(spy.count(), 1);
    EXPECT_EQ(spy.at(0).at(0).toInt(), 0);
}

TEST_F(VUMeterTest, SizeHints)
{
    auto sh = m_meter->sizeHint();
    EXPECT_GT(sh.width(), 0);
    EXPECT_GT(sh.height(), 0);

    auto msh = m_meter->minimumSizeHint();
    EXPECT_GT(msh.width(), 0);
    EXPECT_GT(msh.height(), 0);
}

TEST_F(VUMeterTest, PaintVertical)
{
    m_meter->resize(40, 120);
    m_meter->setLevels({0.5f, 0.7f});
    m_meter->repaint();
    QApplication::processEvents();
    SUCCEED();
}

TEST_F(VUMeterTest, PaintHorizontal)
{
    m_meter->setOrientation(rt::VUMeter::Orientation::Horizontal);
    m_meter->resize(120, 40);
    m_meter->setLevels({0.5f, 0.7f});
    m_meter->repaint();
    QApplication::processEvents();
    SUCCEED();
}
