/*
 * test_timeline_drags.cpp — timeline drags driven by real mouse events.
 *
 * Characterizes what each TimelinePanel drag does today, before its code is
 * reorganized into drag tools (rewrite Stage 9): where the clips end up, that
 * a finished drag is exactly one undo step which undoes and redoes exactly,
 * and that Esc mid-drag restores everything and records nothing.
 *
 * Geometry: 30 fps, 300 px per second (10 px per frame), scroll at 0.
 */

#include <gtest/gtest.h>

#include "command/CommandStack.h"
#include "edit/EditSession.h"
#include "panels/timeline/TimelinePanel.h"
#include "widgets/TimelineTrackWidget.h"
#include "widgets/TimelineRuler.h"
#include "widgets/NLEScrollBar.h"
#include "project/RenderStateHash.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Transition.h"
#include "timeline/VideoClip.h"
#include "timeline/AudioClip.h"
#include "Constants.h"
#include "MediaTaskQueue.h"

#include <QApplication>
#include <QCursor>
#include <QImage>
#include <QPixmap>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QWheelEvent>

#include <algorithm>
#include <memory>
#include <random>
#include <vector>

using namespace rt;

namespace rt {
struct TimelineMediaTestAccess {
    static const auto& subscribers(const TimelinePanel& panel) { return panel.m_waveformSubscribers; }
    static const auto& views(const TimelinePanel& panel) { return panel.m_waveformPeaks; }
    static uint64_t generation(const TimelinePanel& panel) { return panel.m_waveformLoadGeneration; }
    static void deliver(TimelinePanel& panel, const std::string& key, uint64_t generation,
                        TimelinePeaks source)
    {
        panel.applyWaveformPeaks(generation, key, std::move(source));
    }
};
} // namespace rt

namespace {

constexpr int64_t kSecond = kTicksPerSecond;
constexpr int64_t kFrame  = kTicksPerSecond / 30;
constexpr double  kPxPerSecond = 300.0;

void ensureApp()
{
    static int argc = 1;
    static const char* argv[] = {"test_timeline_drags"};
    if (!QApplication::instance())
        new QApplication(argc, const_cast<char**>(argv));
}

TEST(TimelineMedia, PyramidMatchesLinearScan)
{
    std::mt19937 rng(17262u);
    std::vector<float> values(8297);
    for (auto& item : values) item = float(rng() % 10000) / 10000.0f;
    const TimelineWaveform pyramid(values);
    for (int i = 0; i < 2000; ++i) {
        size_t a = rng() % values.size(), b = rng() % values.size();
        if (b < a) std::swap(a, b);
        EXPECT_EQ(pyramid.maximum(a, b + 1),
                  *std::max_element(values.begin() + a, values.begin() + b + 1));
    }
    EXPECT_EQ(pyramid.maximum(13, 13), 0.0f);
    EXPECT_EQ(pyramid.maximum(0, values.size() + 10),
              *std::max_element(values.begin(), values.end()));
}

TEST(TimelineMedia, SplitsShareOneSourcePerStreamAndSkipUnusedVideoDecode)
{
    using Access = TimelineMediaTestAccess;
    ensureApp();
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto file = dir.filePath("missing.mov");
    Timeline timeline;
    auto* video = timeline.addVideoTrack("V1");
    auto picture = std::make_unique<VideoClip>(file.toStdString());
    picture->setDuration(kSecond);
    video->addClip(std::move(picture));
    auto* audio = timeline.addAudioTrack("A1");
    for (int i = 0; i <= 1000; ++i) {
        auto clip = std::make_unique<AudioClip>(file.toStdString());
        clip->setTimelineIn(i * kSecond);
        clip->setDuration(kSecond);
        clip->setAudioStreamIndex(i == 1000 ? 1 : 0);
        audio->addClip(std::move(clip));
    }
    TimelinePanel panel;
    const auto submitted = MediaTaskQueue::instance().statistics().submitted;
    panel.setTimeline(&timeline);
    EXPECT_EQ(MediaTaskQueue::instance().statistics().submitted - submitted, 2u);
    ASSERT_EQ(Access::subscribers(panel).size(), 2u);
    const auto group = std::find_if(Access::subscribers(panel).begin(),
                                    Access::subscribers(panel).end(),
                                    [](const auto& pair) { return pair.second.size() == 1000; });
    ASSERT_NE(group, Access::subscribers(panel).end());
    const auto key = group->first;
    const auto generation = Access::generation(panel);
    auto peaks = std::make_shared<TimelineWaveform>(std::vector<float>(360000, 0.25f));
    Access::deliver(panel, key, generation, peaks);
    ASSERT_EQ(Access::views(panel).size(), 1000u);
    for (const auto& entry : Access::views(panel)) EXPECT_EQ(entry.second, peaks);
    auto* first = static_cast<AudioClip*>(audio->clip(0));
    first->setAudioStreamIndex(1);
    panel.invalidateClipWaveform(first->id());
    EXPECT_FALSE(Access::views(panel).contains(first->id()));
    EXPECT_EQ(Access::views(panel).size(), 999u);
    panel.refreshMediaWaveform(std::filesystem::path(file.toStdWString()));
    Access::deliver(panel, key, generation, peaks);
    EXPECT_TRUE(Access::views(panel).empty());
    panel.setTimeline(nullptr);
    EXPECT_TRUE(Access::subscribers(panel).empty());
}

/// A timeline, an undo stack recording through an EditSession, and a shown
/// TimelinePanel that mouse events are sent to.
struct DragRig
{
    Timeline timeline;
    CommandStack stack;
    EditSession edits{stack};
    std::unique_ptr<TimelinePanel> panel;

    DragRig()
    {
        ensureApp();
        timeline.settings().setFrameRate(30.0);
        edits.setSequenceResolver([this](uint64_t id) -> Timeline* {
            return id == timeline.id() ? &timeline : nullptr;
        });
    }

    ~DragRig() { panel.reset(); }

    Track* videoTrack(const char* name) { return timeline.addVideoTrack(name); }

    Clip* addAudioClip(Track* track, int64_t in, int64_t duration)
    {
        auto clip = std::make_unique<AudioClip>();
        clip->setTimelineIn(in);
        clip->setDuration(duration);
        clip->setSourceDuration(10 * kSecond);
        return track->addClip(std::move(clip));
    }

    /// A clip at [in, in + duration) whose source starts at `sourceIn` and
    /// has ten seconds of media, so trims have room either way.
    Clip* addClip(Track* track, int64_t in, int64_t duration, int64_t sourceIn = kSecond)
    {
        auto clip = std::make_unique<VideoClip>();
        clip->setTimelineIn(in);
        clip->setDuration(duration);
        clip->setSourceIn(sourceIn);
        clip->setSourceDuration(10 * kSecond);
        clip->setSourceFps(30.0);
        return track->addClip(std::move(clip));
    }

    size_t indexOf(const Track* track) const
    {
        for (size_t i = 0; i < timeline.trackCount(); ++i)
            if (timeline.track(i) == track) return i;
        return SIZE_MAX;
    }

    /// Builds the panel once the timeline is set up.
    void show()
    {
        panel = std::make_unique<TimelinePanel>();
        panel->setCommandStack(&stack);
        panel->setTimeline(&timeline);
        panel->setFrameRate(30.0);   // the panel's own grid (it defaults to 60)
        panel->resize(1600, 700);
        panel->show();
        QApplication::processEvents();
        panel->layoutEngine().setPixelsPerSecond(kPxPerSecond);
        panel->layoutEngine().setScrollX(0.0);
        QApplication::processEvents();
    }

    QPointF pointAt(int64_t tick, size_t track) const
    {
        return {panel->headerWidth() + panel->layoutEngine().timeToPixelX(tick),
                static_cast<double>(panel->trackRowRect(track).center().y())};
    }

    void mouse(QEvent::Type type, QPointF pos, Qt::MouseButtons buttons,
               Qt::KeyboardModifiers modifiers = Qt::NoModifier)
    {
        QMouseEvent event(type, pos, panel->mapToGlobal(pos), Qt::LeftButton,
                          buttons, modifiers);
        QApplication::sendEvent(panel.get(), &event);
    }

    /// Press at `from`, move through intermediate points to `to`, release.
    void drag(QPointF from, QPointF to, Qt::KeyboardModifiers modifiers = Qt::NoModifier,
              bool releaseAtEnd = true)
    {
        mouse(QEvent::MouseButtonPress, from, Qt::LeftButton, modifiers);
        constexpr int kSteps = 8;
        for (int i = 1; i <= kSteps; ++i) {
            const QPointF p = from + (to - from) * (static_cast<double>(i) / kSteps);
            mouse(QEvent::MouseMove, p, Qt::LeftButton, modifiers);
        }
        if (releaseAtEnd)
            mouse(QEvent::MouseButtonRelease, to, Qt::NoButton, modifiers);
        QApplication::processEvents();
    }

    void click(QPointF at, Qt::KeyboardModifiers modifiers = Qt::NoModifier)
    {
        mouse(QEvent::MouseButtonPress, at, Qt::LeftButton, modifiers);
        mouse(QEvent::MouseButtonRelease, at, Qt::NoButton, modifiers);
        QApplication::processEvents();
    }

    void escape()
    {
        QKeyEvent press(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QApplication::sendEvent(panel.get(), &press);
        QApplication::processEvents();
    }

    uint64_t state() const { return hashTimelineState(timeline); }

    /// A finished drag is one undo step that undoes to `before` and redoes
    /// to what the drag left.
    void expectOneExactUndoStep(uint64_t before, size_t stepsBefore = 0)
    {
        const uint64_t after = state();
        ASSERT_NE(after, before) << "the drag changed nothing";
        ASSERT_EQ(stack.undoCount(), stepsBefore + 1) << "a drag must record exactly one step";
        stack.undo();
        EXPECT_EQ(state(), before) << "undo did not restore the timeline exactly";
        stack.redo();
        EXPECT_EQ(state(), after) << "redo did not reapply the drag exactly";
    }
};

const Clip* clipById(const Timeline& timeline, uint64_t id, size_t* trackOut = nullptr)
{
    for (size_t t = 0; t < timeline.trackCount(); ++t) {
        const Track* track = timeline.track(t);
        const size_t i = track->findClipIndexById(id);
        if (i < track->clipCount()) {
            if (trackOut) *trackOut = t;
            return track->clip(i);
        }
    }
    return nullptr;
}

} // namespace

// ─── Tool cursors ────────────────────────────────────────────────────────────

TEST(TimelineDrags, ToolCursorsAreDistinctAndPreserveTheApplicationOverride)
{
    DragRig rig;
    rig.videoTrack("V1");
    rig.show();
    ASSERT_EQ(QApplication::overrideCursor(), nullptr);
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const auto cleanup = qScopeGuard([] {
        // The stack was empty on entry. Clean up even if a tool pushed
        // another override and an assertion below failed.
        while (QApplication::overrideCursor()) QApplication::restoreOverrideCursor();
    });

    std::vector<QImage> icons;
    for (const auto tool : {EditTool::Selection, EditTool::Razor, EditTool::Rolling,
                            EditTool::Ripple, EditTool::Slip, EditTool::Slide,
                            EditTool::Text, EditTool::Zoom, EditTool::Eyedropper,
                            EditTool::PenMask, EditTool::EllipseMask, EditTool::RectangleMask}) {
        SCOPED_TRACE(static_cast<int>(tool));
        rig.panel->setActiveTool(tool);
        ASSERT_NE(QApplication::overrideCursor(), nullptr);
        EXPECT_EQ(QApplication::overrideCursor()->shape(), Qt::WaitCursor);
        const auto cursor = rig.panel->cursor();
        if (tool == EditTool::Selection || tool == EditTool::Text) {
            EXPECT_EQ(cursor.shape(), tool == EditTool::Selection ? Qt::ArrowCursor : Qt::IBeamCursor);
            continue;
        }
        ASSERT_EQ(cursor.shape(), Qt::BitmapCursor);
        const auto image = cursor.pixmap().toImage();
        ASSERT_FALSE(image.isNull());
        // Compare artwork, not pixmap cache keys or native resource IDs.
        EXPECT_EQ(std::find(icons.begin(), icons.end(), image), icons.end());
        icons.push_back(image);
    }
}

TEST(TimelineDrags, ZoomCursorTracksAltLocally)
{
    DragRig rig;
    auto* track = rig.videoTrack("V1");
    rig.show();
    ASSERT_EQ(QApplication::overrideCursor(), nullptr);
    const auto cleanup = qScopeGuard([] {
        while (QApplication::overrideCursor()) QApplication::restoreOverrideCursor();
    });
    rig.panel->setActiveTool(EditTool::Zoom);
    const auto point = rig.pointAt(kSecond, rig.indexOf(track));
    auto zoomCursor = [&](Qt::KeyboardModifiers mods) {
        rig.mouse(QEvent::MouseMove, point, Qt::NoButton, mods);
        EXPECT_EQ(QApplication::overrideCursor(), nullptr);
        EXPECT_EQ(rig.panel->cursor().shape(), Qt::BitmapCursor);
        return rig.panel->cursor().pixmap().toImage();
    };
    const auto zoomIn = zoomCursor(Qt::NoModifier);
    const auto zoomOut = zoomCursor(Qt::AltModifier);
    ASSERT_FALSE(zoomIn.isNull());
    ASSERT_FALSE(zoomOut.isNull());
    EXPECT_NE(zoomOut, zoomIn);
    EXPECT_EQ(zoomCursor(Qt::NoModifier), zoomIn);

    // Modifier-only changes must work without requiring another mouse move.
    QKeyEvent down(QEvent::KeyPress, Qt::Key_Alt, Qt::AltModifier);
    QApplication::sendEvent(rig.panel.get(), &down);
    EXPECT_EQ(rig.panel->cursor().pixmap().toImage(), zoomOut);
    QKeyEvent up(QEvent::KeyRelease, Qt::Key_Alt, Qt::NoModifier);
    QApplication::sendEvent(rig.panel.get(), &up);
    EXPECT_EQ(rig.panel->cursor().pixmap().toImage(), zoomIn);
}

TEST(TimelineDrags, CopyIndicatorOnlyAppearsDuringAnAltMove)
{
    DragRig rig;
    auto* track = rig.videoTrack("V1");
    rig.addClip(track, kSecond, 2 * kSecond);
    rig.show();
    const auto start = rig.pointAt(2 * kSecond, rig.indexOf(track));
    rig.drag(start, start + QPointF(70, 0), Qt::AltModifier, false);
    ASSERT_TRUE(rig.panel->isDragInProgress());
    EXPECT_EQ(rig.panel->cursor().shape(), Qt::BitmapCursor);
    rig.mouse(QEvent::MouseMove, start + QPointF(75, 0), Qt::LeftButton);
    EXPECT_EQ(rig.panel->cursor().shape(), Qt::ArrowCursor);
    rig.escape();
    EXPECT_EQ(rig.panel->cursor().shape(), Qt::ArrowCursor);
    EXPECT_EQ(track->clipCount(), 1u);
}

TEST(TimelineDrags, TrimCursorsDistinguishEdgeAndRippleAndRespectShift)
{
    DragRig rig;
    auto* track = rig.videoTrack("V1");
    rig.addClip(track, kSecond, kSecond);
    rig.show();
    const auto row = rig.indexOf(track);
    const auto head = rig.pointAt(kSecond + kFrame / 4, row);
    const auto tail = rig.pointAt(2 * kSecond - kFrame / 4, row);
    auto edgeCursor = [&](QPointF pos) {
        rig.mouse(QEvent::MouseMove, pos, Qt::NoButton);
        EXPECT_EQ(rig.panel->cursor().shape(), Qt::BitmapCursor);
        return rig.panel->cursor().pixmap().toImage();
    };

    rig.panel->setActiveTool(EditTool::Selection);
    const auto trimHead = edgeCursor(head);
    const auto trimTail = edgeCursor(tail);
    EXPECT_NE(trimHead, trimTail);
    rig.mouse(QEvent::MouseMove, tail, Qt::NoButton, Qt::ShiftModifier);
    EXPECT_EQ(rig.panel->cursor().shape(), Qt::ArrowCursor);
    EXPECT_EQ(edgeCursor(tail), trimTail);

    rig.panel->setActiveTool(EditTool::Ripple);
    const auto rippleHead = edgeCursor(head);
    const auto rippleTail = edgeCursor(tail);
    EXPECT_NE(rippleHead, rippleTail);
    EXPECT_NE(rippleHead, trimHead);
    EXPECT_NE(rippleTail, trimTail);
}

TEST(TimelineDrags, SlipCursorSurvivesReleaseAndEscape)
{
    DragRig rig;
    auto* track = rig.videoTrack("V1");
    rig.addClip(track, kSecond, kSecond, 2 * kSecond);
    rig.show();
    const auto row = rig.indexOf(track);
    const auto from = rig.pointAt(kSecond + kSecond / 2, row);
    const auto to = rig.pointAt(kSecond + kSecond / 2 + 5 * kFrame, row);
    rig.panel->setActiveTool(EditTool::Slip);
    const auto slip = rig.panel->cursor().pixmap().toImage();
    ASSERT_FALSE(slip.isNull());
    rig.drag(from, to);
    EXPECT_EQ(rig.panel->cursor().pixmap().toImage(), slip);
    rig.drag(from, to, Qt::NoModifier, /*releaseAtEnd=*/false);
    ASSERT_TRUE(rig.panel->isDragInProgress());
    rig.escape();
    EXPECT_EQ(rig.panel->cursor().pixmap().toImage(), slip);
}

TEST(TimelineDrags, RazorCursorFollowsTheCutAndSurvivesGapDrags)
{
    DragRig rig;
    auto* track = rig.videoTrack("V1");
    rig.addClip(track, kSecond, 2 * kSecond);
    rig.show();
    const auto row = rig.indexOf(track);
    auto* view = rig.panel->findChild<TimelineTrackWidget*>();
    ASSERT_NE(view, nullptr);

    rig.panel->setActiveTool(EditTool::Razor);
    const auto cut = rig.pointAt(2 * kSecond, row);
    rig.mouse(QEvent::MouseMove, cut, Qt::NoButton);
    const QCursor blade = view->cursor();
    ASSERT_EQ(blade.shape(), Qt::BitmapCursor);
    ASSERT_FALSE(blade.pixmap().isNull());
    EXPECT_EQ(blade.hotSpot(), QPoint(4, 16));
    EXPECT_EQ(QApplication::overrideCursor(), nullptr);

    rig.click(cut);
    ASSERT_EQ(track->clipCount(), 2u);
    EXPECT_EQ(track->clip(0)->timelineOut(), 2 * kSecond);
    EXPECT_EQ(track->clip(1)->timelineIn(), 2 * kSecond);
    EXPECT_EQ(rig.panel->cursor(), blade);

    rig.drag(rig.pointAt(0, row), rig.pointAt(kSecond / 2, row));
    EXPECT_EQ(rig.panel->cursor(), blade);
    EXPECT_EQ(rig.stack.undoCount(), 1u);

    rig.panel->setActiveTool(EditTool::Selection);
    EXPECT_EQ(rig.panel->cursor().shape(), Qt::ArrowCursor);
}

TEST(TimelineDrags, RazorMotionRepaintsOnlyThePreviousAndCurrentGuides)
{
    DragRig rig;
    auto* track = rig.videoTrack("V1");
    for (int i = 0; i < 140; ++i)
        rig.addClip(track, i * kFrame, kFrame);
    rig.show();
    auto* view = rig.panel->findChild<TimelineTrackWidget*>();
    ASSERT_NE(view, nullptr);
    rig.panel->setActiveTool(EditTool::Razor);
    QApplication::processEvents();

    struct PaintProbe : QObject {
        QRegion painted;
        bool eventFilter(QObject*, QEvent* event) override
        {
            if (event->type() == QEvent::Paint)
                painted += static_cast<QPaintEvent*>(event)->region();
            return false;
        }
    } probe;
    view->installEventFilter(&probe);
    const int y = view->height() / 2;
    auto move = [&](int x) {
        probe.painted = {};
        const QPointF pos(x, y);
        QMouseEvent event(QEvent::MouseMove, pos, view->mapToGlobal(pos),
                          Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(view, &event);
        QApplication::processEvents();
    };
    move(5);
    ASSERT_TRUE(probe.painted.contains(QPoint(5, y)));
    int previous = 5;
    int widest = 0;
    for (int i = 1; i <= 100; ++i) {
        // Alternate ends of a dense track, including the very first clip.
        const int x = i % 2 ? 1200 - i * 5 : i * 5 + 5;
        move(x);
        EXPECT_TRUE(probe.painted.contains(QPoint(previous, y)));
        EXPECT_TRUE(probe.painted.contains(QPoint(x, y)));
        int columns = 0;
        for (const auto& rect : probe.painted) columns += rect.width();
        widest = std::max(widest, columns);
        previous = x;
    }
    EXPECT_LE(widest, 32);
    move(previous);
    EXPECT_TRUE(probe.painted.isEmpty());
    move(0); // A clip boundary clears the last guide.
    EXPECT_TRUE(probe.painted.contains(QPoint(previous, y)));
    EXPECT_FALSE(probe.painted.contains(QPoint(0, y)));
}

TEST(TimelineDrags, RazorStripsRestoreTheWaveformAndAdjacentSelection)
{
    DragRig rig;
    auto* track = rig.timeline.addAudioTrack("A1");
    rig.addAudioClip(track, 0, kSecond);
    auto* clip = rig.addAudioClip(track, kSecond, 3 * kSecond);
    TimelineWaveformCache peaks;
    peaks[clip->id()] = std::make_shared<TimelineWaveform>(std::vector<float>(300, 0.8f));
    TimelineLayoutEngine layout;
    layout.setPixelsPerSecond(kPxPerSecond);
    TimelineTrackWidget view;
    view.resize(1280, 80);
    view.setTrack(track, 0);
    view.setLayoutEngine(&layout);
    view.setWaveformCache(&peaks);
    view.setSelectedClips({0});

    // Replay a fast jump with the left strip just touching the selection
    // glow. Both the original and destination must match a full repaint.
    QImage buffer(view.size(), QImage::Format_ARGB32_Premultiplied);
    view.setRazorTick(layout.pixelXToTime(309));
    view.render(&buffer);
    const QRegion damage = QRegion(303, 0, 13, view.height()) + QRect(894, 0, 13, view.height());
    view.setRazorTick(layout.pixelXToTime(900));
    view.render(&buffer, damage.boundingRect().topLeft(), damage);
    QImage expected(buffer.size(), buffer.format());
    view.render(&expected);
    if (buffer != expected) {
        QRect differences;
        for (int y = 0; y < buffer.height(); ++y)
            for (int x = 0; x < buffer.width(); ++x)
                if (buffer.pixel(x, y) != expected.pixel(x, y))
                    differences |= QRect(x, y, 1, 1);
        FAIL() << "Partial redraw left differences at " << differences.x() << ", "
               << differences.y() << " over " << differences.width() << " by "
               << differences.height() << " pixels";
    }
}

// ─── Click ───────────────────────────────────────────────────────────────────

TEST(TimelineDrags, ClickSelectsAndChangesNothing)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const Clip* clip = rig.addClip(v1, kSecond, kSecond);
    const uint64_t id = clip->id();
    rig.show();
    const uint64_t before = rig.state();

    rig.click(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(v1)));

    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
    EXPECT_TRUE(rig.panel->selection().isSelected({rig.indexOf(v1), id}));
    EXPECT_FALSE(rig.panel->isDragInProgress());
}

// ─── Clip move ───────────────────────────────────────────────────────────────

TEST(TimelineDrags, MoveAlongTheTrack)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t id = rig.addClip(v1, kSecond, kSecond)->id();
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(kSecond + kSecond / 2, t),
             rig.pointAt(kSecond + kSecond / 2 + 12 * kFrame, t));

    const Clip* moved = clipById(rig.timeline, id);
    ASSERT_NE(moved, nullptr);
    EXPECT_EQ(moved->timelineIn(), kSecond + 12 * kFrame);
    EXPECT_EQ(moved->duration(), kSecond);
    EXPECT_FALSE(rig.panel->isDragInProgress());
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, MoveToAnotherTrack)
{
    DragRig rig;
    Track* v2 = rig.videoTrack("V2");
    Track* v1 = rig.videoTrack("V1");
    const uint64_t id = rig.addClip(v1, kSecond, kSecond)->id();
    rig.show();
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(v1)),
             rig.pointAt(kSecond + kSecond / 2, rig.indexOf(v2)));

    size_t track = SIZE_MAX;
    const Clip* moved = clipById(rig.timeline, id, &track);
    ASSERT_NE(moved, nullptr);
    EXPECT_EQ(track, rig.indexOf(v2));
    EXPECT_EQ(moved->timelineIn(), kSecond);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, GroupMoveClampsAtTimeZero)
{
    // Two selected clips dragged left past tick 0: the GROUP stops when the
    // leftmost reaches 0, so their spacing is kept (feedback-group-move-clamp).
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond / 2)->id();
    const uint64_t b = rig.addClip(v1, 2 * kSecond, kSecond / 2)->id();
    rig.show();
    const size_t t = rig.indexOf(v1);
    rig.panel->selection().selectClip({t, a}, false);
    rig.panel->selection().selectClip({t, b}, true);
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(2 * kSecond + kSecond / 4, t),
             rig.pointAt(kSecond / 4, t));   // two seconds left

    EXPECT_EQ(clipById(rig.timeline, a)->timelineIn(), 0);
    EXPECT_EQ(clipById(rig.timeline, b)->timelineIn(), kSecond);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, VideoGroupStopsAtBottomVideoTrackWithoutDeletingClips)
{
    DragRig rig;
    Track* upper = rig.videoTrack("V2");
    Track* lower = rig.videoTrack("V1");
    Track* audio = rig.timeline.addAudioTrack("A1");
    const uint64_t a = rig.addClip(upper, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(lower, kSecond, kSecond)->id();
    rig.show();
    rig.panel->selection().selectClip({rig.indexOf(upper), a}, false);
    rig.panel->selection().selectClip({rig.indexOf(lower), b}, true);
    const uint64_t before = rig.state();
    const QPointF to = rig.pointAt(kSecond + kSecond / 2, rig.indexOf(audio));
    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(upper)), to,
             Qt::NoModifier, false);
    EXPECT_EQ(rig.state(), before) << "live group must stop together at the boundary";
    rig.mouse(QEvent::MouseButtonRelease, to, Qt::NoButton);
    EXPECT_NE(clipById(rig.timeline, a), nullptr);
    EXPECT_NE(clipById(rig.timeline, b), nullptr);
    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, AudioGroupStopsAtTopAudioTrackWithoutDeletingClips)
{
    DragRig rig;
    Track* video = rig.videoTrack("V1");
    Track* upper = rig.timeline.addAudioTrack("A1");
    Track* lower = rig.timeline.addAudioTrack("A2");
    const uint64_t a = rig.addAudioClip(upper, kSecond, kSecond)->id();
    const uint64_t b = rig.addAudioClip(lower, kSecond, kSecond)->id();
    rig.show();
    rig.panel->selection().selectClip({rig.indexOf(upper), a}, false);
    rig.panel->selection().selectClip({rig.indexOf(lower), b}, true);
    const uint64_t before = rig.state();
    const QPointF to = rig.pointAt(kSecond + kSecond / 2, rig.indexOf(video));
    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(lower)), to,
             Qt::NoModifier, false);
    EXPECT_EQ(rig.state(), before) << "live group must stop together at the boundary";
    rig.mouse(QEvent::MouseButtonRelease, to, Qt::NoButton);
    EXPECT_NE(clipById(rig.timeline, a), nullptr);
    EXPECT_NE(clipById(rig.timeline, b), nullptr);
    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, VideoGroupMovesOnlyAsFarAsItsLowestClipCanGo)
{
    DragRig rig;
    Track* top = rig.videoTrack("V3");
    Track* middle = rig.videoTrack("V2");
    Track* bottom = rig.videoTrack("V1");
    Track* audio = rig.timeline.addAudioTrack("A1");
    const uint64_t a = rig.addClip(top, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(middle, kSecond, kSecond)->id();
    rig.show();
    rig.panel->selection().selectClip({rig.indexOf(top), a}, false);
    rig.panel->selection().selectClip({rig.indexOf(middle), b}, true);
    const uint64_t before = rig.state();
    const QPointF to = rig.pointAt(2 * kSecond, rig.indexOf(audio));
    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(top)), to,
             Qt::ControlModifier, false);
    auto checkPositions = [&] {
        size_t ta = SIZE_MAX, tb = SIZE_MAX;
        ASSERT_NE(clipById(rig.timeline, a, &ta), nullptr);
        ASSERT_NE(clipById(rig.timeline, b, &tb), nullptr);
        EXPECT_EQ(ta, rig.indexOf(middle));
        EXPECT_EQ(tb, rig.indexOf(bottom));
        EXPECT_EQ(clipById(rig.timeline, a)->timelineIn(), kSecond + kSecond / 2);
        EXPECT_EQ(clipById(rig.timeline, b)->timelineIn(), kSecond + kSecond / 2);
    };
    checkPositions();
    rig.mouse(QEvent::MouseButtonRelease, to, Qt::NoButton, Qt::ControlModifier);
    checkPositions();
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, AudioGroupMovesOnlyAsFarAsItsHighestClipCanGo)
{
    DragRig rig;
    Track* video = rig.videoTrack("V1");
    Track* top = rig.timeline.addAudioTrack("A1");
    Track* middle = rig.timeline.addAudioTrack("A2");
    Track* bottom = rig.timeline.addAudioTrack("A3");
    const uint64_t a = rig.addAudioClip(middle, kSecond, kSecond)->id();
    const uint64_t b = rig.addAudioClip(bottom, kSecond, kSecond)->id();
    rig.show();
    rig.panel->selection().selectClip({rig.indexOf(middle), a}, false);
    rig.panel->selection().selectClip({rig.indexOf(bottom), b}, true);
    const uint64_t before = rig.state();
    const QPointF to = rig.pointAt(2 * kSecond, rig.indexOf(video));
    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(bottom)), to,
             Qt::ControlModifier, false);
    auto checkPositions = [&] {
        size_t ta = SIZE_MAX, tb = SIZE_MAX;
        ASSERT_NE(clipById(rig.timeline, a, &ta), nullptr);
        ASSERT_NE(clipById(rig.timeline, b, &tb), nullptr);
        EXPECT_EQ(ta, rig.indexOf(top));
        EXPECT_EQ(tb, rig.indexOf(middle));
        EXPECT_EQ(clipById(rig.timeline, a)->timelineIn(), kSecond + kSecond / 2);
        EXPECT_EQ(clipById(rig.timeline, b)->timelineIn(), kSecond + kSecond / 2);
    };
    checkPositions();
    rig.mouse(QEvent::MouseButtonRelease, to, Qt::NoButton, Qt::ControlModifier);
    checkPositions();
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, GroupCanReturnFromBoundaryAndCancelWithoutLosingClips)
{
    DragRig rig;
    Track* top = rig.videoTrack("V3");
    Track* middle = rig.videoTrack("V2");
    Track* bottom = rig.videoTrack("V1");
    Track* audio = rig.timeline.addAudioTrack("A1");
    const uint64_t a = rig.addClip(middle, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(bottom, kSecond, kSecond)->id();
    rig.show();
    rig.panel->selection().selectClip({rig.indexOf(middle), a}, false);
    rig.panel->selection().selectClip({rig.indexOf(bottom), b}, true);
    const uint64_t before = rig.state();
    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(middle)),
             rig.pointAt(kSecond + kSecond / 2, rig.indexOf(audio)), Qt::NoModifier, false);
    EXPECT_EQ(rig.state(), before);
    rig.mouse(QEvent::MouseMove, rig.pointAt(kSecond + kSecond / 2, rig.indexOf(top)), Qt::LeftButton);
    size_t ta = SIZE_MAX, tb = SIZE_MAX;
    ASSERT_NE(clipById(rig.timeline, a, &ta), nullptr);
    ASSERT_NE(clipById(rig.timeline, b, &tb), nullptr);
    EXPECT_EQ(ta, rig.indexOf(top));
    EXPECT_EQ(tb, rig.indexOf(middle));
    rig.escape();
    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, LinkedClipTakesItsVideoUpWhileItsAudioStaysOnA1)
{
    // Premiere: dragging a linked clip from V1 to V2 leaves its audio on A1.
    DragRig rig;
    Track* topVideo = rig.videoTrack("V2");
    Track* video = rig.videoTrack("V1");
    Track* audio = rig.timeline.addAudioTrack("A1");
    rig.timeline.addAudioTrack("A2");
    const uint64_t v = rig.addClip(video, kSecond, kSecond)->id();
    const uint64_t a = rig.addAudioClip(audio, kSecond, kSecond)->id();
    rig.show();
    rig.panel->selection().selectClip({rig.indexOf(video), v}, false);
    rig.panel->selection().selectClip({rig.indexOf(audio), a}, true);
    const uint64_t before = rig.state();
    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(video)),
             rig.pointAt(kSecond + kSecond / 2, rig.indexOf(topVideo)));
    size_t tv = SIZE_MAX, ta = SIZE_MAX;
    ASSERT_NE(clipById(rig.timeline, v, &tv), nullptr);
    ASSERT_NE(clipById(rig.timeline, a, &ta), nullptr);
    EXPECT_EQ(tv, rig.indexOf(topVideo));
    EXPECT_EQ(ta, rig.indexOf(audio));
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, StackRaisedPastTheTopAudioTrackKeepsEveryClip)
{
    // A video with its audio on A1 and A2, all selected, grabbed by the A2
    // clip and dragged up into the video tracks: the audio stops together
    // at the top (each clip keeps its own track), the video goes up.
    DragRig rig;
    Track* topVideo = rig.videoTrack("V2");
    Track* video = rig.videoTrack("V1");
    Track* upper = rig.timeline.addAudioTrack("A1");
    Track* lower = rig.timeline.addAudioTrack("A2");
    const uint64_t v = rig.addClip(video, kSecond, kSecond)->id();
    const uint64_t a1 = rig.addAudioClip(upper, kSecond, kSecond)->id();
    const uint64_t a2 = rig.addAudioClip(lower, kSecond, kSecond)->id();
    rig.show();
    rig.panel->selection().selectClip({rig.indexOf(video), v}, false);
    rig.panel->selection().selectClip({rig.indexOf(upper), a1}, true);
    rig.panel->selection().selectClip({rig.indexOf(lower), a2}, true);
    const uint64_t before = rig.state();
    const QPointF to = rig.pointAt(kSecond + kSecond / 2, rig.indexOf(topVideo));
    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(lower)), to,
             Qt::NoModifier, false);
    auto checkTracks = [&] {
        size_t tv = SIZE_MAX, t1 = SIZE_MAX, t2 = SIZE_MAX;
        ASSERT_NE(clipById(rig.timeline, v, &tv), nullptr);
        ASSERT_NE(clipById(rig.timeline, a1, &t1), nullptr);
        ASSERT_NE(clipById(rig.timeline, a2, &t2), nullptr);
        EXPECT_EQ(tv, rig.indexOf(topVideo));
        EXPECT_EQ(t1, rig.indexOf(upper));
        EXPECT_EQ(t2, rig.indexOf(lower));
    };
    checkTracks();
    rig.mouse(QEvent::MouseButtonRelease, to, Qt::NoButton);
    checkTracks();
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, VideoGroupCanStillCreateATrackAboveAndUndoExactly)
{
    DragRig rig;
    Track* top = rig.videoTrack("V2");
    Track* bottom = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(top, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(bottom, kSecond, kSecond)->id();
    rig.show();
    rig.panel->selection().selectClip({rig.indexOf(top), a}, false);
    rig.panel->selection().selectClip({rig.indexOf(bottom), b}, true);
    const uint64_t before = rig.state();
    const size_t tracksBefore = rig.timeline.trackCount();
    QPointF to = rig.pointAt(kSecond + kSecond / 2, rig.indexOf(top));
    to.setY(rig.panel->trackRowRect(rig.indexOf(top)).top() + 2);
    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(bottom)), to);
    size_t ta = SIZE_MAX, tb = SIZE_MAX;
    ASSERT_NE(clipById(rig.timeline, a, &ta), nullptr);
    ASSERT_NE(clipById(rig.timeline, b, &tb), nullptr);
    EXPECT_EQ(rig.timeline.trackCount(), tracksBefore + 1);
    EXPECT_EQ(ta + 1, rig.indexOf(top));
    EXPECT_EQ(tb, rig.indexOf(top));
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, LinkedClipCreatesATrackAboveForItsVideoOnly)
{
    DragRig rig;
    Track* video = rig.videoTrack("V1");
    Track* audio = rig.timeline.addAudioTrack("A1");
    const uint64_t v = rig.addClip(video, kSecond, kSecond)->id();
    const uint64_t a = rig.addAudioClip(audio, kSecond, kSecond)->id();
    rig.show();
    rig.panel->selection().selectClip({rig.indexOf(video), v}, false);
    rig.panel->selection().selectClip({rig.indexOf(audio), a}, true);
    const uint64_t before = rig.state();
    const size_t tracksBefore = rig.timeline.trackCount();
    QPointF to = rig.pointAt(kSecond + kSecond / 2, rig.indexOf(video));
    to.setY(rig.panel->trackRowRect(rig.indexOf(video)).top() + 2);
    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(video)), to);
    size_t tv = SIZE_MAX, ta = SIZE_MAX;
    ASSERT_NE(clipById(rig.timeline, v, &tv), nullptr);
    ASSERT_NE(clipById(rig.timeline, a, &ta), nullptr);
    EXPECT_EQ(rig.timeline.trackCount(), tracksBefore + 1);
    EXPECT_EQ(tv + 1, rig.indexOf(video));
    EXPECT_EQ(ta, rig.indexOf(audio));
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, BlockedGroupDoesNotLeaveAnEmptyGhostTrack)
{
    // The lower clip can't follow the upper one into the new track: the
    // locked row above it is in the way, so the group stays put.
    DragRig rig;
    Track* top = rig.videoTrack("V3");
    Track* locked = rig.videoTrack("V2");
    Track* bottom = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(top, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(bottom, kSecond, kSecond)->id();
    locked->setLocked(true);
    rig.show();
    rig.panel->selection().selectClip({rig.indexOf(top), a}, false);
    rig.panel->selection().selectClip({rig.indexOf(bottom), b}, true);
    const uint64_t before = rig.state();
    QPointF to = rig.pointAt(kSecond + kSecond / 2, rig.indexOf(top));
    to.setY(rig.panel->trackRowRect(rig.indexOf(top)).top() + 2);
    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(top)), to);
    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, EscapeDuringMoveRestoresAndRecordsNothing)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, kSecond, kSecond);
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(kSecond + kSecond / 2, t),
             rig.pointAt(2 * kSecond + kSecond / 2, t), Qt::NoModifier,
             /*releaseAtEnd=*/false);
    ASSERT_TRUE(rig.panel->isDragInProgress());
    ASSERT_NE(rig.state(), before) << "the move should apply live";
    rig.escape();

    EXPECT_FALSE(rig.panel->isDragInProgress());
    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

// ─── Trims ───────────────────────────────────────────────────────────────────

TEST(TimelineDrags, TrimTail)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t id = rig.addClip(v1, kSecond, kSecond)->id();
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    // Grab just inside the tail, drag 9 frames right.
    rig.drag(rig.pointAt(2 * kSecond - kFrame / 4, t),
             rig.pointAt(2 * kSecond - kFrame / 4 + 9 * kFrame, t));

    const Clip* clip = clipById(rig.timeline, id);
    EXPECT_EQ(clip->timelineIn(), kSecond);
    EXPECT_EQ(clip->duration(), kSecond + 9 * kFrame);
    EXPECT_EQ(clip->sourceIn(), kSecond);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, TrimHead)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t id = rig.addClip(v1, kSecond, kSecond)->id();
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    // Grab just inside the head, drag 6 frames right (shorter clip).
    rig.drag(rig.pointAt(kSecond + kFrame / 4, t),
             rig.pointAt(kSecond + kFrame / 4 + 6 * kFrame, t));

    const Clip* clip = clipById(rig.timeline, id);
    EXPECT_EQ(clip->timelineIn(), kSecond + 6 * kFrame);
    EXPECT_EQ(clip->duration(), kSecond - 6 * kFrame);
    EXPECT_EQ(clip->sourceIn(), kSecond + 6 * kFrame);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, EscapeDuringTrimRestoresAndRecordsNothing)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, kSecond, kSecond);
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(2 * kSecond - kFrame / 4, t),
             rig.pointAt(2 * kSecond + 9 * kFrame, t), Qt::NoModifier,
             /*releaseAtEnd=*/false);
    ASSERT_TRUE(rig.panel->isDragInProgress());
    rig.escape();

    EXPECT_FALSE(rig.panel->isDragInProgress());
    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, TrimSnapsToTheNeighboursEdge)
{
    // A tail dragged to within a few pixels of the next clip's head lands
    // exactly on it.
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    rig.addClip(v1, 3 * kSecond, kSecond);
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    QPointF to = rig.pointAt(3 * kSecond, t);
    to.rx() -= 3.0;   // 0.3 frame short of the head
    rig.drag(rig.pointAt(2 * kSecond - kFrame / 4, t), to);

    EXPECT_EQ(clipById(rig.timeline, a)->timelineOut(), 3 * kSecond);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, DropAboveTheTopTrackCreatesAVideoTrack)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t id = rig.addClip(v1, kSecond, kSecond)->id();
    rig.show();
    const size_t tracksBefore = rig.timeline.trackCount();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    QPointF to = rig.pointAt(kSecond + kSecond / 2, t);
    to.setY(rig.panel->trackRowRect(t).top() + 2);   // the new-track band
    rig.drag(rig.pointAt(kSecond + kSecond / 2, t), to);

    ASSERT_EQ(rig.timeline.trackCount(), tracksBefore + 1);
    size_t track = SIZE_MAX;
    ASSERT_NE(clipById(rig.timeline, id, &track), nullptr);
    EXPECT_NE(track, rig.indexOf(v1)) << "the clip should be on the new track";
    EXPECT_EQ(rig.timeline.track(track)->type(), TrackType::Video);
    rig.expectOneExactUndoStep(before);
}

// ─── Rolling edit ────────────────────────────────────────────────────────────

TEST(TimelineDrags, RollingEditMovesTheCut)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(v1, 2 * kSecond, kSecond)->id();
    rig.show();
    rig.panel->setActiveTool(EditTool::Rolling);
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(2 * kSecond, t), rig.pointAt(2 * kSecond + 6 * kFrame, t));

    const Clip* left = clipById(rig.timeline, a);
    const Clip* right = clipById(rig.timeline, b);
    EXPECT_EQ(left->timelineIn(), kSecond);
    EXPECT_EQ(left->duration(), kSecond + 6 * kFrame);
    EXPECT_EQ(right->timelineIn(), 2 * kSecond + 6 * kFrame);
    EXPECT_EQ(right->duration(), kSecond - 6 * kFrame);
    EXPECT_EQ(right->sourceIn(), kSecond + 6 * kFrame);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, RollingEditRollsSelectedCutsOnOtherTracks)
{
    DragRig rig;
    Track* v2 = rig.videoTrack("V2");
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a1 = rig.addClip(v1, kSecond, kSecond)->id();
    rig.addClip(v1, 2 * kSecond, kSecond);
    const uint64_t a2 = rig.addClip(v2, kSecond, kSecond)->id();
    rig.addClip(v2, 2 * kSecond, kSecond);
    rig.show();
    const size_t t1 = rig.indexOf(v1);
    const size_t t2 = rig.indexOf(v2);
    rig.panel->selection().selectClip({t1, a1}, false);
    rig.panel->selection().selectClip({t2, a2}, true);
    rig.panel->setActiveTool(EditTool::Rolling);
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(2 * kSecond, t1), rig.pointAt(2 * kSecond - 4 * kFrame, t1));

    EXPECT_EQ(clipById(rig.timeline, a1)->timelineOut(), 2 * kSecond - 4 * kFrame);
    EXPECT_EQ(clipById(rig.timeline, a2)->timelineOut(), 2 * kSecond - 4 * kFrame);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, EscapeDuringRollRestoresAndRecordsNothing)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, kSecond, kSecond);
    rig.addClip(v1, 2 * kSecond, kSecond);
    rig.show();
    rig.panel->setActiveTool(EditTool::Rolling);
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(2 * kSecond, t), rig.pointAt(2 * kSecond + 6 * kFrame, t),
             Qt::NoModifier, /*releaseAtEnd=*/false);
    ASSERT_TRUE(rig.panel->isDragInProgress());
    rig.escape();

    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

// ─── Slip / slide ────────────────────────────────────────────────────────────

TEST(TimelineDrags, SlipShiftsOnlyTheSource)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t id = rig.addClip(v1, kSecond, kSecond, 2 * kSecond)->id();
    rig.show();
    rig.panel->setActiveTool(EditTool::Slip);
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(kSecond + kSecond / 2, t),
             rig.pointAt(kSecond + kSecond / 2 + 5 * kFrame, t));

    const Clip* clip = clipById(rig.timeline, id);
    EXPECT_EQ(clip->timelineIn(), kSecond);
    EXPECT_EQ(clip->duration(), kSecond);
    // The source moves with the mouse (Premiere): a drag to the right shows
    // earlier source frames.
    EXPECT_EQ(clip->sourceIn(), 2 * kSecond - 5 * kFrame);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, SlideMovesTheClipBetweenItsNeighbours)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, 0, kSecond)->id();
    const uint64_t b = rig.addClip(v1, kSecond, kSecond)->id();
    const uint64_t c = rig.addClip(v1, 2 * kSecond, kSecond)->id();
    rig.show();
    rig.panel->setActiveTool(EditTool::Slide);
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(kSecond + kSecond / 2, t),
             rig.pointAt(kSecond + kSecond / 2 + 6 * kFrame, t));

    EXPECT_EQ(clipById(rig.timeline, b)->timelineIn(), kSecond + 6 * kFrame);
    EXPECT_EQ(clipById(rig.timeline, b)->duration(), kSecond);
    EXPECT_EQ(clipById(rig.timeline, a)->timelineOut(), kSecond + 6 * kFrame);
    EXPECT_EQ(clipById(rig.timeline, c)->timelineIn(), 2 * kSecond + 6 * kFrame);
    EXPECT_EQ(clipById(rig.timeline, c)->timelineOut(), 3 * kSecond);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, EscapeDuringSlipAndSlideRestoresAndRecordsNothing)
{
    for (const EditTool tool : {EditTool::Slip, EditTool::Slide}) {
        DragRig rig;
        Track* v1 = rig.videoTrack("V1");
        rig.addClip(v1, 0, kSecond);
        rig.addClip(v1, kSecond, kSecond);
        rig.addClip(v1, 2 * kSecond, kSecond);
        rig.show();
        rig.panel->setActiveTool(tool);
        const uint64_t before = rig.state();
        const size_t t = rig.indexOf(v1);

        rig.drag(rig.pointAt(kSecond + kSecond / 2, t),
                 rig.pointAt(kSecond + kSecond / 2 + 6 * kFrame, t),
                 Qt::NoModifier, /*releaseAtEnd=*/false);
        ASSERT_TRUE(rig.panel->isDragInProgress());
        rig.escape();

        EXPECT_EQ(rig.state(), before) << static_cast<int>(tool);
        EXPECT_EQ(rig.stack.undoCount(), 0u) << static_cast<int>(tool);
    }
}

// ─── Transitions ─────────────────────────────────────────────────────────────

namespace {
/// Two touching clips with a 10-frame cross dissolve on the cut at 2 s.
struct DissolveScene
{
    uint64_t a{0}, b{0};
    size_t track{0};

    explicit DissolveScene(DragRig& rig)
    {
        Track* v1 = rig.videoTrack("V1");
        a = rig.addClip(v1, kSecond, kSecond)->id();
        b = rig.addClip(v1, 2 * kSecond, kSecond)->id();
        Transition t;
        t.duration = 10 * kFrame;
        t.leftClipId = a;
        t.rightClipId = b;
        t.editPointTick = 2 * kSecond;
        v1->addTransition(t);
        rig.show();
        track = rig.indexOf(v1);
    }
};
} // namespace

TEST(TimelineDrags, TransitionEdgeTrimChangesItsDuration)
{
    DragRig rig;
    DissolveScene scene(rig);
    const uint64_t before = rig.state();

    // Start edge at 2 s - 5 frames; drag it 3 frames further left.
    rig.drag(rig.pointAt(2 * kSecond - 5 * kFrame, scene.track),
             rig.pointAt(2 * kSecond - 8 * kFrame, scene.track));

    const Track* track = rig.timeline.track(scene.track);
    ASSERT_EQ(track->transitionCount(), 1u);
    EXPECT_EQ(track->transition(0)->duration, 16 * kFrame);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, EscapeDuringTransitionTrimRestoresAndRecordsNothing)
{
    DragRig rig;
    DissolveScene scene(rig);
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(2 * kSecond - 5 * kFrame, scene.track),
             rig.pointAt(2 * kSecond - 8 * kFrame, scene.track),
             Qt::NoModifier, /*releaseAtEnd=*/false);
    ASSERT_TRUE(rig.panel->isDragInProgress());
    rig.escape();

    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, TransitionHandleDragAddsATransition)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, kSecond, kSecond);
    rig.addClip(v1, 2 * kSecond, kSecond);
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    // The handle: the top band of the left clip's tail, inside the clip.
    QPointF from = rig.pointAt(2 * kSecond, t);
    from.rx() -= 5.0;
    from.setY(rig.panel->trackRowRect(t).top() + 6);
    rig.drag(from, from - QPointF(80.0, 0.0));

    ASSERT_EQ(rig.timeline.track(t)->transitionCount(), 1u);
    EXPECT_GT(rig.timeline.track(t)->transition(0)->duration, 0);
    rig.expectOneExactUndoStep(before);
}

// ─── Marquee ─────────────────────────────────────────────────────────────────

TEST(TimelineDrags, MarqueeSelectsTheClipsItTouches)
{
    DragRig rig;
    Track* v2 = rig.videoTrack("V2");
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(v2, kSecond, kSecond)->id();
    const uint64_t far = rig.addClip(v1, 4 * kSecond, kSecond)->id();
    rig.show();
    const uint64_t before = rig.state();
    const size_t t1 = rig.indexOf(v1);
    const size_t t2 = rig.indexOf(v2);

    rig.drag(rig.pointAt(3 * kSecond, t1), rig.pointAt(kSecond + kSecond / 2, t2));

    EXPECT_TRUE(rig.panel->selection().isSelected({t1, a}));
    EXPECT_TRUE(rig.panel->selection().isSelected({t2, b}));
    EXPECT_FALSE(rig.panel->selection().isSelected({t1, far}));
    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, ShiftMarqueeAddsToTheSelection)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    const uint64_t far = rig.addClip(v1, 4 * kSecond, kSecond)->id();
    rig.show();
    const size_t t = rig.indexOf(v1);
    rig.panel->selection().selectClip({t, far}, false);

    rig.drag(rig.pointAt(3 * kSecond, t), rig.pointAt(kSecond + kSecond / 2, t),
             Qt::ShiftModifier);

    EXPECT_TRUE(rig.panel->selection().isSelected({t, a}));
    EXPECT_TRUE(rig.panel->selection().isSelected({t, far}));
}

// ─── Interrupted drags (lost mouse capture) ──────────────────────────────────

TEST(TimelineDrags, PressDuringAnUnfinishedMovePutsTheClipBack)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, kSecond, kSecond);
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(kSecond + kSecond / 2, t),
             rig.pointAt(2 * kSecond + kSecond / 2, t), Qt::NoModifier,
             /*releaseAtEnd=*/false);
    ASSERT_NE(rig.state(), before);
    // The release never arrives; the next press lands on empty space.
    rig.click(rig.pointAt(6 * kSecond, t));

    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, PressDuringAnUnfinishedTrimKeepsItAsOneStep)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t id = rig.addClip(v1, kSecond, kSecond)->id();
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(2 * kSecond - kFrame / 4, t),
             rig.pointAt(2 * kSecond - kFrame / 4 + 9 * kFrame, t),
             Qt::NoModifier, /*releaseAtEnd=*/false);
    rig.click(rig.pointAt(6 * kSecond, t));

    EXPECT_EQ(clipById(rig.timeline, id)->duration(), kSecond + 9 * kFrame);
    rig.expectOneExactUndoStep(before);
}

// ─── Ripple tool ─────────────────────────────────────────────────────────────

TEST(TimelineDrags, RippleToolTailPushesTheClipsAfter)
{
    // The tail follows the mouse and the next clip moves with it (it used to
    // stay put: the Ripple tool trimmed like the Selection tool).
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(v1, 3 * kSecond, kSecond)->id();
    rig.show();
    rig.panel->setActiveTool(EditTool::Ripple);
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(2 * kSecond - kFrame / 4, t),
             rig.pointAt(2 * kSecond - kFrame / 4 + 9 * kFrame, t));

    EXPECT_EQ(clipById(rig.timeline, a)->duration(), kSecond + 9 * kFrame);
    EXPECT_EQ(clipById(rig.timeline, b)->timelineIn(), 3 * kSecond + 9 * kFrame);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, RippleToolHeadStaysAndPullsTheClipsAfter)
{
    // The head stays at 1 s while the drag cuts 6 frames of source there;
    // the next clip closes up by 6 frames.
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(v1, 3 * kSecond, kSecond)->id();
    rig.show();
    rig.panel->setActiveTool(EditTool::Ripple);
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(kSecond + kFrame / 4, t),
             rig.pointAt(kSecond + kFrame / 4 + 6 * kFrame, t));

    const Clip* clip = clipById(rig.timeline, a);
    EXPECT_EQ(clip->timelineIn(), kSecond);
    EXPECT_EQ(clip->duration(), kSecond - 6 * kFrame);
    EXPECT_EQ(clip->sourceIn(), kSecond + 6 * kFrame);
    EXPECT_EQ(clipById(rig.timeline, b)->timelineIn(), 3 * kSecond - 6 * kFrame);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, EscapeDuringARippleTrimRestoresAndRecordsNothing)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, kSecond, kSecond);
    rig.addClip(v1, 3 * kSecond, kSecond);
    rig.show();
    rig.panel->setActiveTool(EditTool::Ripple);
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(2 * kSecond - kFrame / 4, t),
             rig.pointAt(2 * kSecond + 9 * kFrame, t), Qt::NoModifier,
             /*releaseAtEnd=*/false);
    ASSERT_NE(rig.state(), before);
    rig.escape();

    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, TrimMovesEverySelectedClipsEdge)
{
    // Two selected clips on two tracks: trimming one tail extends both by
    // the same delta.
    DragRig rig;
    Track* v2 = rig.videoTrack("V2");
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(v2, kSecond, kSecond / 2)->id();
    rig.show();
    const size_t t1 = rig.indexOf(v1);
    const size_t t2 = rig.indexOf(v2);
    rig.panel->selection().selectClip({t1, a}, false);
    rig.panel->selection().selectClip({t2, b}, true);
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(2 * kSecond - kFrame / 4, t1),
             rig.pointAt(2 * kSecond - kFrame / 4 + 7 * kFrame, t1));

    EXPECT_EQ(clipById(rig.timeline, a)->duration(), kSecond + 7 * kFrame);
    EXPECT_EQ(clipById(rig.timeline, b)->duration(), kSecond / 2 + 7 * kFrame);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, CtrlTrimDoesNotSnap)
{
    // The same drag as TrimSnapsToTheNeighboursEdge, with Ctrl held: the
    // tail stops where the mouse is (frame-quantized), short of the head.
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    rig.addClip(v1, 3 * kSecond, kSecond);
    rig.show();
    const size_t t = rig.indexOf(v1);

    QPointF to = rig.pointAt(3 * kSecond - kFrame, t);
    rig.drag(rig.pointAt(2 * kSecond - kFrame / 4, t), to, Qt::ControlModifier);

    EXPECT_EQ(clipById(rig.timeline, a)->timelineOut(), 3 * kSecond - kFrame);
}

TEST(TimelineDrags, PressDuringAnUnfinishedRollPutsTheCutBack)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, kSecond, kSecond);
    rig.addClip(v1, 2 * kSecond, kSecond);
    rig.show();
    rig.panel->setActiveTool(EditTool::Rolling);
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(2 * kSecond, t), rig.pointAt(2 * kSecond + 6 * kFrame, t),
             Qt::NoModifier, /*releaseAtEnd=*/false);
    ASSERT_NE(rig.state(), before);
    rig.click(rig.pointAt(6 * kSecond, t));

    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, RollingEditCarriesTheDissolveOnTheCut)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(v1, 2 * kSecond, kSecond)->id();
    Transition dissolve;
    dissolve.duration = 10 * kFrame;
    dissolve.leftClipId = a;
    dissolve.rightClipId = b;
    dissolve.editPointTick = 2 * kSecond;
    v1->addTransition(dissolve);
    rig.show();
    rig.panel->setActiveTool(EditTool::Rolling);
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(2 * kSecond, t), rig.pointAt(2 * kSecond - 5 * kFrame, t));

    ASSERT_EQ(rig.timeline.track(t)->transitionCount(), 1u);
    EXPECT_EQ(rig.timeline.track(t)->transition(0)->editPointTick, 2 * kSecond - 5 * kFrame);
    EXPECT_EQ(clipById(rig.timeline, a)->timelineOut(), 2 * kSecond - 5 * kFrame);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, RollingEditStopsAtTheRightClipsSourceStart)
{
    // The right clip's media starts 4 frames before its in-point: the cut
    // can roll left by at most 4 frames.
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    const uint64_t b = rig.addClip(v1, 2 * kSecond, kSecond, 4 * kFrame)->id();
    rig.show();
    rig.panel->setActiveTool(EditTool::Rolling);
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(2 * kSecond, t), rig.pointAt(2 * kSecond - 15 * kFrame, t));

    EXPECT_EQ(clipById(rig.timeline, a)->timelineOut(), 2 * kSecond - 4 * kFrame);
    EXPECT_EQ(clipById(rig.timeline, b)->sourceIn(), 0);
}

namespace {
/// The transition handle on the tail of the clip ending at `tail`.
QPointF tailHandle(DragRig& rig, int64_t tail, size_t track)
{
    QPointF p = rig.pointAt(tail, track);
    p.rx() -= 5.0;
    p.setY(rig.panel->trackRowRect(track).top() + 6);
    return p;
}
} // namespace

TEST(TimelineDrags, ToolCursorStopsAtRulerHeaderAndScrollBar)
{
    DragRig rig;
    auto* track = rig.videoTrack("V1");
    rig.addClip(track, kSecond, 12 * kSecond);
    rig.show();
    auto* ruler = rig.panel->findChild<TimelineRuler*>();
    auto* header = rig.panel->findChild<TrackHeader*>();
    auto* scroll = rig.panel->findChild<NLEScrollBar*>();
    ASSERT_TRUE(ruler && header && scroll);
    rig.panel->setActiveTool(EditTool::Razor);
    EXPECT_EQ(ruler->cursor().shape(), Qt::PointingHandCursor);
    EXPECT_NE(header->cursor().shape(), Qt::BitmapCursor);
    EXPECT_NE(scroll->cursor().shape(), Qt::BitmapCursor);
    auto send = [](QWidget* widget, QEvent::Type type, Qt::MouseButtons buttons) {
        const QPointF pos = widget->rect().center();
        QMouseEvent event(type, pos, widget->mapToGlobal(pos), Qt::LeftButton, buttons, Qt::NoModifier);
        QApplication::sendEvent(widget, &event);
    };
    send(ruler, QEvent::MouseButtonPress, Qt::LeftButton);
    EXPECT_EQ(ruler->cursor().shape(), Qt::SizeHorCursor);
    send(ruler, QEvent::MouseButtonRelease, Qt::NoButton);
    EXPECT_EQ(ruler->cursor().shape(), Qt::PointingHandCursor);
    send(scroll, QEvent::MouseButtonPress, Qt::LeftButton);
    EXPECT_EQ(scroll->cursor().shape(), Qt::ClosedHandCursor);
    send(scroll, QEvent::MouseButtonRelease, Qt::NoButton);
    EXPECT_NE(scroll->cursor().shape(), Qt::ClosedHandCursor);
    EXPECT_EQ(rig.panel->cursor().shape(), Qt::BitmapCursor);
}

TEST(TimelineDrags, TransitionHandleCursorYieldsToModifiersAndLockedTracks)
{
    DragRig rig;
    auto* track = rig.videoTrack("V1");
    rig.addClip(track, kSecond, kSecond);
    rig.show();
    const auto pos = tailHandle(rig, 2 * kSecond, rig.indexOf(track));
    rig.mouse(QEvent::MouseMove, pos, Qt::NoButton);
    EXPECT_EQ(rig.panel->cursor().shape(), Qt::PointingHandCursor);
    for (auto mod : {Qt::AltModifier, Qt::ControlModifier}) {
        rig.mouse(QEvent::MouseMove, pos, Qt::NoButton, mod);
        EXPECT_EQ(rig.panel->cursor().shape(), Qt::BitmapCursor);
    }
    rig.mouse(QEvent::MouseMove, pos, Qt::NoButton, Qt::ShiftModifier);
    EXPECT_EQ(rig.panel->cursor().shape(), Qt::ArrowCursor);
    track->setLocked(true);
    rig.mouse(QEvent::MouseMove, pos, Qt::NoButton);
    EXPECT_EQ(rig.panel->cursor().shape(), Qt::ArrowCursor);
}

TEST(TimelineDrags, ClickOnATransitionHandleAddsNothing)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, kSecond, kSecond);
    rig.addClip(v1, 2 * kSecond, kSecond);
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.click(tailHandle(rig, 2 * kSecond, t));

    EXPECT_EQ(rig.timeline.track(t)->transitionCount(), 0u);
    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, EscapeDuringATransitionHandleDragAddsNothing)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, kSecond, kSecond);
    rig.addClip(v1, 2 * kSecond, kSecond);
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    const QPointF from = tailHandle(rig, 2 * kSecond, t);
    rig.drag(from, from - QPointF(80.0, 0.0), Qt::NoModifier, /*releaseAtEnd=*/false);
    ASSERT_EQ(rig.timeline.track(t)->transitionCount(), 1u) << "the drag should add it live";
    rig.escape();

    EXPECT_EQ(rig.timeline.track(t)->transitionCount(), 0u);
    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(TimelineDrags, FadeOutEdgeTrimFollowsTheCursor)
{
    // A fade-out on a lone clip's tail: its start edge sits at the tail minus
    // the duration; dragging it left lengthens the fade.
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t a = rig.addClip(v1, kSecond, kSecond)->id();
    Transition fade;
    fade.duration = 10 * kFrame;
    fade.leftClipId = a;
    fade.rightClipId = 0;
    fade.editPointTick = 2 * kSecond;
    v1->addTransition(fade);
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(2 * kSecond - 10 * kFrame, t),
             rig.pointAt(2 * kSecond - 14 * kFrame, t));

    ASSERT_EQ(rig.timeline.track(t)->transitionCount(), 1u);
    EXPECT_EQ(rig.timeline.track(t)->transition(0)->duration, 14 * kFrame);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, AltDragCopiesTheClip)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    const uint64_t id = rig.addClip(v1, kSecond, kSecond)->id();
    rig.show();
    const uint64_t before = rig.state();
    const size_t t = rig.indexOf(v1);

    rig.drag(rig.pointAt(kSecond + kSecond / 2, t),
             rig.pointAt(3 * kSecond + kSecond / 2, t), Qt::AltModifier);

    const Track* track = rig.timeline.track(t);
    ASSERT_EQ(track->clipCount(), 2u) << "Alt-drag should leave the original and add a copy";
    EXPECT_EQ(clipById(rig.timeline, id)->timelineIn(), kSecond);
    bool copyAtThree = false;
    for (size_t i = 0; i < track->clipCount(); ++i)
        copyAtThree |= track->clip(i)->id() != id && track->clip(i)->timelineIn() == 3 * kSecond;
    EXPECT_TRUE(copyAtThree);
    rig.expectOneExactUndoStep(before);
}

namespace {
/// A clip on V1 with a 10-frame fade-in, and an empty V2 above.
struct FadedClipScene
{
    uint64_t clip{0};
    size_t v1{0}, v2{0};

    explicit FadedClipScene(DragRig& rig)
    {
        Track* top = rig.videoTrack("V2");
        Track* bottom = rig.videoTrack("V1");
        clip = rig.addClip(bottom, kSecond, kSecond)->id();
        Transition fade;
        fade.duration = 10 * kFrame;
        fade.leftClipId = 0;
        fade.rightClipId = clip;
        fade.editPointTick = kSecond;
        bottom->addTransition(fade);
        rig.show();
        v1 = rig.indexOf(bottom);
        v2 = rig.indexOf(top);
    }
};
} // namespace

TEST(TimelineDrags, CrossTrackMoveCarriesTheClipsTransition)
{
    DragRig rig;
    FadedClipScene scene(rig);
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(kSecond + kSecond / 2, scene.v1),
             rig.pointAt(kSecond + kSecond / 2, scene.v2));

    size_t track = SIZE_MAX;
    ASSERT_NE(clipById(rig.timeline, scene.clip, &track), nullptr);
    EXPECT_EQ(track, scene.v2);
    EXPECT_EQ(rig.timeline.track(scene.v2)->transitionCount(), 1u);
    EXPECT_EQ(rig.timeline.track(scene.v1)->transitionCount(), 0u);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, EscapeAfterACrossTrackMoveRestoresTheTransition)
{
    DragRig rig;
    FadedClipScene scene(rig);
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(kSecond + kSecond / 2, scene.v1),
             rig.pointAt(kSecond + kSecond / 2, scene.v2), Qt::NoModifier,
             /*releaseAtEnd=*/false);
    ASSERT_TRUE(rig.panel->isDragInProgress());
    rig.escape();

    EXPECT_EQ(rig.state(), before);
    EXPECT_EQ(rig.timeline.track(scene.v1)->transitionCount(), 1u);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

// ── Overwrite: the dropped clip wins, and the cut it covers goes ──────────

TEST(TimelineDrags, DraggingTheRightClipIntoTheLeftRemovesTheirTransition)
{
    // It used to follow B's head onto the new cut (Premiere drops it).
    DragRig rig;
    DissolveScene scene(rig);   // A [1 s, 2 s) | B [2 s, 3 s), dissolve at 2 s
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(2 * kSecond + kSecond / 2, scene.track),
             rig.pointAt(2 * kSecond, scene.track));   // half a second left

    EXPECT_EQ(clipById(rig.timeline, scene.b)->timelineIn(), kSecond + kSecond / 2);
    EXPECT_EQ(clipById(rig.timeline, scene.a)->timelineOut(), kSecond + kSecond / 2);
    EXPECT_EQ(rig.timeline.track(scene.track)->transitionCount(), 0u);
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, DraggingTheLeftClipIntoTheRightRemovesTheirTransition)
{
    DragRig rig;
    DissolveScene scene(rig);
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(kSecond + kSecond / 2, scene.track),
             rig.pointAt(2 * kSecond, scene.track));   // half a second right

    EXPECT_EQ(clipById(rig.timeline, scene.a)->timelineOut(), 2 * kSecond + kSecond / 2);
    EXPECT_EQ(clipById(rig.timeline, scene.b)->timelineIn(), 2 * kSecond + kSecond / 2);
    EXPECT_EQ(rig.timeline.track(scene.track)->transitionCount(), 0u);
    rig.expectOneExactUndoStep(before);
}

namespace {
void expectStartOrder(const Track& track)
{
    for (size_t i = 1; i < track.clipCount(); ++i)
        EXPECT_LE(track.clip(i - 1)->timelineIn(), track.clip(i)->timelineIn())
            << "clip " << i << " is listed out of start order";
}
} // namespace

TEST(TimelineDrags, ClipDroppedOnAnotherTrackOverwritesAClipStartingOnTheSameFrame)
{
    // A Crown clip lined up on a Wells clip's first frame: the track lists
    // the moved clip after the one already there, which used to be taken
    // for the moved clip and overwrote it instead.
    DragRig rig;
    Track* v2 = rig.videoTrack("V2");
    Track* v1 = rig.videoTrack("V1");
    const uint64_t wells = rig.addClip(v1, kSecond, 2 * kSecond)->id();
    const uint64_t crown = rig.addClip(v2, kSecond, kSecond)->id();
    rig.show();
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(v2)),
             rig.pointAt(kSecond + kSecond / 2, rig.indexOf(v1)));

    size_t track = SIZE_MAX;
    const Clip* moved = clipById(rig.timeline, crown, &track);
    ASSERT_NE(moved, nullptr);
    EXPECT_EQ(track, rig.indexOf(v1));
    EXPECT_EQ(moved->timelineIn(), kSecond);
    EXPECT_EQ(moved->duration(), kSecond);
    const Clip* rest = clipById(rig.timeline, wells);
    ASSERT_NE(rest, nullptr);
    EXPECT_EQ(rest->timelineIn(), 2 * kSecond);
    EXPECT_EQ(rest->duration(), kSecond);
    // The overwritten clip's head moved past the dropped one; the track must
    // still list clips in start order or the timeline stops drawing one.
    expectStartOrder(*rig.timeline.track(rig.indexOf(v1)));
    rig.expectOneExactUndoStep(before);
}

TEST(TimelineDrags, AltCopyOntoAClipStartingOnTheSameFrameOverwritesIt)
{
    DragRig rig;
    Track* v2 = rig.videoTrack("V2");
    Track* v1 = rig.videoTrack("V1");
    const uint64_t under = rig.addClip(v1, kSecond, 2 * kSecond)->id();
    const uint64_t original = rig.addClip(v2, kSecond, kSecond)->id();
    rig.show();
    const uint64_t before = rig.state();

    rig.drag(rig.pointAt(kSecond + kSecond / 2, rig.indexOf(v2)),
             rig.pointAt(kSecond + kSecond / 2, rig.indexOf(v1)), Qt::AltModifier);

    EXPECT_NE(clipById(rig.timeline, original), nullptr);   // copy, not move
    const Track* bottom = rig.timeline.track(rig.indexOf(v1));
    ASSERT_EQ(bottom->clipCount(), 2u);
    const Clip* copy = bottom->clip(0)->id() == under ? bottom->clip(1) : bottom->clip(0);
    EXPECT_EQ(copy->timelineIn(), kSecond);
    EXPECT_EQ(copy->duration(), kSecond);
    const Clip* rest = clipById(rig.timeline, under);
    ASSERT_NE(rest, nullptr);
    EXPECT_EQ(rest->timelineIn(), 2 * kSecond);
    EXPECT_EQ(rest->duration(), kSecond);
    // The overwritten clip's head moved past the dropped one; the track must
    // still list clips in start order or the timeline stops drawing one.
    expectStartOrder(*rig.timeline.track(rig.indexOf(v1)));
    rig.expectOneExactUndoStep(before);
}

// ── Wheel: scroll and track height follow how far the wheel turned ────────

namespace {
void sendWheel(DragRig& rig, QPointF pos, int angle, Qt::KeyboardModifiers modifiers)
{
    QWheelEvent event(pos, rig.panel->mapToGlobal(pos), QPoint(), QPoint(0, angle),
                      Qt::NoButton, modifiers, Qt::NoScrollPhase, false);
    QApplication::sendEvent(rig.panel.get(), &event);
}
} // namespace

TEST(TimelineWheel, ScrollMovesByTheFractionOfANotchTurned)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, 0, 60 * kSecond);
    rig.show();
    rig.panel->layoutEngine().setScrollX(1000.0);
    const QPointF at = rig.pointAt(kSecond, rig.indexOf(v1));

    sendWheel(rig, at, 120, Qt::NoModifier);   // one notch up: 50 px earlier
    EXPECT_DOUBLE_EQ(rig.panel->layoutEngine().scrollX(), 950.0);
    sendWheel(rig, at, -30, Qt::NoModifier);   // a quarter notch down (smooth wheel)
    EXPECT_DOUBLE_EQ(rig.panel->layoutEngine().scrollX(), 962.5);
}

TEST(TimelineDrags, RazorGuideStaysUnderThePointerAcrossTracksScrollAndSplit)
{
    DragRig rig;
    auto* video = rig.videoTrack("V1");
    auto* audio = rig.timeline.addAudioTrack("A1");
    rig.addClip(video, 0, 10 * kSecond);
    rig.addAudioClip(audio, 0, 10 * kSecond);
    rig.show();
    auto row = [&](Track* track) -> TimelineTrackWidget* {
        for (auto* view : rig.panel->findChildren<TimelineTrackWidget*>())
            if (view->trackIndex() == rig.indexOf(track)) return view;
        return nullptr;
    };
    auto* v = row(video);
    auto* a = row(audio);
    ASSERT_NE(v, nullptr);
    ASSERT_NE(a, nullptr);
    const auto pos = rig.pointAt(2 * kSecond, rig.indexOf(video));
    const auto sound = rig.pointAt(2 * kSecond, rig.indexOf(audio));
    const auto picture = v->grab().toImage();
    const auto waveform = a->grab().toImage();
    rig.panel->setActiveTool(EditTool::Razor);
    rig.mouse(QEvent::MouseMove, pos, Qt::NoButton);
    EXPECT_NE(v->grab().toImage(), picture);
    rig.mouse(QEvent::MouseMove, sound, Qt::NoButton);
    EXPECT_EQ(v->grab().toImage(), picture);
    EXPECT_NE(a->grab().toImage(), waveform);
    audio->setLocked(true);
    rig.mouse(QEvent::MouseMove, sound + QPointF(5, 0), Qt::NoButton);
    const auto locked = a->grab().toImage();
    rig.mouse(QEvent::MouseMove, pos, Qt::NoButton);
    EXPECT_EQ(a->grab().toImage(), locked);

    // The media moves 50 pixels left. The blade stays at x=600.
    sendWheel(rig, pos, -120, Qt::NoModifier);
    const auto guide = v->grab().toImage();
    rig.panel->setActiveTool(EditTool::Slip);
    const auto clean = v->grab().toImage();
    auto strip = [&](const QImage& image, int x) {
        const auto scale = image.devicePixelRatio();
        return image.copy(qRound((x - 6) * scale), 0, qRound(13 * scale), image.height());
    };
    EXPECT_EQ(strip(guide, 550), strip(clean, 550));
    EXPECT_NE(strip(guide, 600), strip(clean, 600));
    rig.panel->setActiveTool(EditTool::Razor);
    EXPECT_EQ(v->grab().toImage(), guide);
    rig.click(pos);
    ASSERT_EQ(video->clipCount(), 2u);
    EXPECT_EQ(video->clip(1)->timelineIn(), 2 * kSecond + 5 * kFrame);
    const auto split = v->grab().toImage();
    rig.panel->setActiveTool(EditTool::Slip);
    EXPECT_EQ(v->grab().toImage(), split);
}

TEST(TimelineWheel, ShiftWheelTrackHeightMovesByTheFractionOfANotchTurned)
{
    DragRig rig;
    Track* v1 = rig.videoTrack("V1");
    rig.addClip(v1, 0, 10 * kSecond);
    rig.show();
    const float before = v1->height();

    sendWheel(rig, rig.pointAt(kSecond, rig.indexOf(v1)), 60, Qt::ShiftModifier);
    EXPECT_FLOAT_EQ(v1->height(), before + 5.0f);   // half a notch of 10 px
}
