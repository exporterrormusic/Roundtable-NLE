/*
 * test_workspace_wiring.cpp — characterization harness for TimelineWorkspace.
 *
 * Stage 11 splits the workspace hub into modules with no user-visible
 * change. These tests pin what the hub does today, through its public
 * surface and the panels' own signals:
 *   - the dock layout after buildPanels() (names, areas, tab groups);
 *   - clip selection reaching the clip panels, and deselection clearing them;
 *   - the playhead reaching playback and the toolbar timecode;
 *   - in/out points reaching the Program Monitor mini-timeline;
 *   - the sequence tab bar following the project's open sequences;
 *   - recorded edits and undo reaching the render snapshot, including an
 *     edit to a sequence that isn't open and a change that never signalled;
 *   - a picture drawn beside the monitor keeping out of everyone's way.
 */

#include <gtest/gtest.h>

#include "command/CommandStack.h"
#include "command/commands/ClipCommands.h"
#include "edit/EditSession.h"
#include "effects/ColorGrading.h"
#include "effects/Effect.h"
#include "panels/characters/ShotComposerInternal.h"
#include "panels/effects/ColorGradingPanel.h"
#include "panels/effects/EffectControlsPanel.h"
#include "panels/effects/GraphicsEditorPanel.h"
#include "panels/monitors/ProgramMonitor.h"
#include "panels/project/ProjectBin.h"
#include "panels/properties/PropertiesPanel.h"
#include "panels/timeline/DockBehavior.h"
#include "panels/timeline/StillRenderer.h"
#include "panels/timeline/TimelinePanel.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "playback/EngineContracts.h"
#include "playback/PlaybackController.h"
#include "project/Project.h"
#include "Settings.h"
#include "spine/ShotPreset.h"
#include "timeline/AudioClip.h"
#include "timeline/EditOperations.h"
#include "timeline/GraphicClip.h"
#include "timeline/SequenceClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/VideoClip.h"
#include "widgets/MiniTimeline.h"
#include "widgets/MediaDragTreeWidget.h"
#include "cache/FrameCache.h"
#include "panels/monitors/SourceMonitor.h"
#include "playback/MediaPool.h"
#include "CompositeService.h"
#include "timeline/SpineClip.h"
#ifdef ROUNDTABLE_HAS_SPINE
#include <spine/SkeletonData.h>
#include <spine/BoneData.h>
#endif
#include "../gpu/IndexedVideoFixture.h"

#include <QApplication>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMouseEvent>
#include <QLabel>
#include <QMainWindow>
#include <QMessageBox>
#include <QSignalSpy>
#include <QSplitter>
#include <QTemporaryDir>
#include <QSettings>
#include <QStringList>
#include <QTabBar>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidgetItemIterator>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>
#include <memory>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

// Feed the same drag coordinates through the production watcher without
// moving the desktop cursor or depending on the platform's mouse grab.
struct DockDragTestAccess {
    static QWidget* preview(DockEdgeDragWatcher& w) { return w.m_overlay; }
    static QDockWidget* hover(DockEdgeDragWatcher& w, QPoint pos) {
        w.updateEdgeHighlight(pos);
        return w.m_dropTarget;
    }
    static void release(DockEdgeDragWatcher& w, QPoint pos) { w.finishDrag(pos); }
};

namespace {

void ensureApp()
{
    static int argc = 1;
    static const char* argv[] = {"test_workspace_wiring"};
    // A workspace opens in the saved layout of whoever runs the tests. Start
    // every one from the stock layout instead, in a disposable store.
    static QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());
    rt::appSettings().clear();
    if (!QApplication::instance()) {
        // On the real desktop the mouse and other windows can take the focus.
        qputenv("QT_QPA_PLATFORM", "offscreen");
        new QApplication(argc, const_cast<char**>(argv));
    }
}

// A project with two sequences, a clip on V1 of the first, and a workspace
// built over it the way MainWindow does (dependencies, build, project).
struct Rig
{
    rt::Project project;
    rt::Timeline* seq0{nullptr};
    rt::Timeline* seq1{nullptr};
    rt::Track* v1{nullptr};
    rt::Clip* clip{nullptr};
    rt::CommandStack stack;
    rt::EditSession edits{stack};
    rt::PlaybackController playback;
    std::unique_ptr<rt::TimelineWorkspace> ws;

    Rig()
    {
        ensureApp();
        // A new Project starts with one sequence; use it as the first.
        seq0 = project.sequenceCount() ? project.sequence(0)
                                       : project.addSequence("Sequence 01");
        seq0->setName("Sequence 01");
        seq1 = project.addSequence("Sequence 02");
        project.setActiveSequence(0);
        v1 = seq0->addVideoTrack("V1");
        auto c = std::make_unique<rt::VideoClip>();
        c->setDuration(48000);
        clip = v1->addClip(std::move(c));

        edits.setSequenceResolver([this](uint64_t id) -> rt::Timeline* {
            for (size_t i = 0; i < project.sequenceCount(); ++i)
                if (project.sequence(i)->id() == id) return project.sequence(i);
            return nullptr;
        });
        playback.setTimeline(seq0);

        ws = std::make_unique<rt::TimelineWorkspace>();
        ws->setCommandStack(&stack);
        ws->setPlaybackController(&playback);
        ws->setTimeline(seq0);
        ws->buildPanels();
        ws->setProject(&project);
        ws->resize(1600, 1000);
        ws->show();
        QApplication::processEvents();
    }

    ~Rig() { ws.reset(); }

    size_t v1Index() const
    {
        for (size_t i = 0; i < seq0->trackCount(); ++i)
            if (seq0->track(i) == v1) return i;
        return 0;
    }

    QTabBar* sequenceTabs() const
    {
        return ws->findChild<QTabBar*>(QStringLiteral("SequenceTabBar"));
    }
};

// One line per dock: name, owning main window, area, its tab group.
QString dockLayoutFingerprint(const rt::TimelineWorkspace& ws)
{
    QStringList lines;
    const auto& docks = ws.dockWidgets();
    for (auto it = docks.begin(); it != docks.end(); ++it) {
        QDockWidget* dock = it.value();
        auto* host = qobject_cast<QMainWindow*>(dock->parentWidget());
        QString area = QStringLiteral("-");
        QStringList tabs;
        if (host) {
            area = QString::number(static_cast<int>(host->dockWidgetArea(dock)));
            for (QDockWidget* t : host->tabifiedDockWidgets(dock))
                tabs << t->windowTitle();
            tabs.sort();
        }
        lines << QStringLiteral("%1|%2|%3|%4|%5")
                     .arg(it.key(), host ? host->objectName() : QStringLiteral("?"),
                          area, tabs.join(QLatin1Char(',')),
                          dock->isHidden() ? QStringLiteral("hidden")
                                           : QStringLiteral("shown"));
    }
    return lines.join(QLatin1Char('\n'));
}

} // namespace

TEST(WorkspaceWiring, DockPreviewStaysVisibleAndWorkspaceSwitchCancelsRelease)
{
    Rig rig;
    auto& ws = *rig.ws;
    ws.applyDualMonitorLayout();
    QTest::qWait(25);
    auto* watcher = ws.findChild<DockEdgeDragWatcher*>();
    auto* bin = ws.dockForPanel("Project Bin");
    auto* program = ws.dockForPanel("Program Monitor");
    ASSERT_TRUE(watcher && bin && program);
    auto* host = qobject_cast<QMainWindow*>(program->parentWidget());
    ASSERT_TRUE(host);
    bin->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::TopDockWidgetArea);
    const auto areas = bin->allowedAreas();
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QSettings saved(dir.filePath("saved.ini"), QSettings::IniFormat);
    ws.saveDockLayout(saved);
    struct Events final : QObject {
        int shows = 0, hides = 0;
        bool eventFilter(QObject*, QEvent* event) override {
            if (event->type() == QEvent::Show) ++shows;
            if (event->type() == QEvent::Hide) ++hides;
            return false;
        }
    } events;
    auto* preview = DockDragTestAccess::preview(*watcher);
    preview->installEventFilter(&events);
    bin->setFloating(true);
    QTest::qWait(20);
    watcher->beginExternalDrag(bin);
    const auto center = program->mapToGlobal(program->rect().center());
    const auto split = program->mapToGlobal(QPoint(10, program->height() / 2));
    const auto edge = ws.mapToGlobal(QPoint(2, ws.height() / 2));
    for (int i = 0; i < 20; ++i)
        ASSERT_EQ(DockDragTestAccess::hover(*watcher, center), program);
    const auto full = preview->size();
    EXPECT_EQ(DockDragTestAccess::hover(*watcher, split), program);
    EXPECT_LT(preview->width(), full.width());
    EXPECT_EQ(DockDragTestAccess::hover(*watcher, edge), nullptr);
    EXPECT_EQ(DockDragTestAccess::hover(*watcher, center), program);
    EXPECT_EQ(preview->size(), full);
    EXPECT_EQ(events.shows, 1);
    EXPECT_EQ(events.hides, 0);
    EXPECT_EQ(DockDragTestAccess::hover(*watcher, ws.mapToGlobal(QPoint(-60, -60))), nullptr);
    EXPECT_TRUE(preview->isHidden());
    EXPECT_EQ(events.hides, 1);
    DockDragTestAccess::release(*watcher, center);
    ASSERT_TRUE(bin->property("_rt_edgeDrop").toBool());
    ASSERT_TRUE(ws.restoreDockLayout(saved));
    QTest::qWait(30);
    EXPECT_FALSE(bin->property("_rt_edgeDrop").toBool());
    EXPECT_EQ(bin->allowedAreas(), areas);
    EXPECT_FALSE(bin->isFloating());
    EXPECT_EQ(host->dockWidgetArea(bin), Qt::LeftDockWidgetArea);
    EXPECT_FALSE(host->tabifiedDockWidgets(program).contains(bin));

    // A completed drop still joins the target tab group.
    bin->setFloating(true);
    QTest::qWait(20);
    watcher->beginExternalDrag(bin);
    DockDragTestAccess::release(*watcher, program->mapToGlobal(program->rect().center()));
    QTest::qWait(30);
    EXPECT_FALSE(bin->isFloating());
    EXPECT_TRUE(host->tabifiedDockWidgets(program).contains(bin));
    EXPECT_EQ(bin->allowedAreas(), areas);
}

TEST(WorkspaceWiring, DockWatcherLeavesOtherTabBarsAndHiddenBarsAlone)
{
    Rig rig;
    auto* sequence = rig.sequenceTabs();
    ASSERT_NE(sequence, nullptr);
    QTabBar secondary(rig.ws->projectBin());
    secondary.addTab("Source Monitor"); // A name collision is not a dock.
    auto check = [](QTabBar* bar) {
        bar->setElideMode(Qt::ElideRight);
        bar->setExpanding(true);
        bar->setUsesScrollButtons(false);
        bar->hide();
        QEvent change(QEvent::LayoutRequest);
        QApplication::sendEvent(bar, &change);
        EXPECT_TRUE(bar->isHidden());
        EXPECT_EQ(bar->elideMode(), Qt::ElideRight);
        EXPECT_TRUE(bar->expanding());
        EXPECT_FALSE(bar->usesScrollButtons());
        EXPECT_FALSE(bar->property("roundtableDockTabBar").toBool());
    };
    check(&secondary);
    check(sequence);
}

TEST(WorkspaceWiring, DockHoverRetainsFocusWithinPanelAndDuringTextEntry)
{
    Rig rig;
    auto* bin = rig.ws->dockForPanel("Project Bin");
    auto* program = rig.ws->dockForPanel("Program Monitor");
    ASSERT_TRUE(bin && program);
    rig.ws->applyDualMonitorLayout();
    QApplication::setActiveWindow(rig.ws.get());
    QWidget focused(bin->widget());
    QLineEdit entry(bin->widget());
    focused.show();
    entry.show();
    auto enter = [](QWidget* widget) {
        QEnterEvent event(QPointF(1, 1), QPointF(1, 1), widget->mapToGlobal(QPoint(1, 1)));
        QApplication::sendEvent(widget, &event);
    };
    focused.setFocus();
    ASSERT_TRUE(focused.hasFocus());
    enter(bin->widget());
    EXPECT_TRUE(focused.hasFocus());
    entry.setFocus();
    ASSERT_TRUE(entry.hasFocus());
    enter(program->widget());
    EXPECT_TRUE(entry.hasFocus());
    focused.setFocus();
    enter(program->widget());
    EXPECT_TRUE(program->widget()->hasFocus() ||
                program->widget()->isAncestorOf(QApplication::focusWidget()));
}

TEST(WorkspaceWiring, DockTabReorderStillDetachesThePressedPanel)
{
    Rig rig;
    rig.ws->applyDualMonitorLayout();
    auto* watcher = rig.ws->findChild<DockEdgeDragWatcher*>();
    auto* program = rig.ws->dockForPanel("Program Monitor");
    auto* source = rig.ws->dockForPanel("Source Monitor");
    ASSERT_TRUE(watcher && program && source);
    auto* host = qobject_cast<QMainWindow*>(program->parentWidget());
    ASSERT_NE(host, nullptr);
    host->tabifyDockWidget(program, source);
    program->raise();
    QTest::qWait(30);
    QTabBar* bar = nullptr;
    int index = -1;
    for (auto* tabs : rig.ws->findChildren<QTabBar*>()) {
        if (!tabs->property("roundtableDockTabBar").toBool() || !tabs->isVisible()) continue;
        for (int i = 0; i < tabs->count(); ++i) {
            if (tabs->tabText(i) == program->windowTitle()) {
                bar = tabs;
                index = i;
            }
        }
    }
    ASSERT_TRUE(bar);
    ASSERT_EQ(bar->count(), 2);
    const auto pos = bar->tabRect(index).center();
    QMouseEvent press(QEvent::MouseButtonPress, pos, bar->mapToGlobal(pos),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(bar, &press);
    bar->moveTab(index, 1 - index);
    const auto outside = pos + QPoint(0, 80);
    QMouseEvent move(QEvent::MouseMove, outside, bar->mapToGlobal(outside),
                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(bar, &move);
    EXPECT_TRUE(program->isFloating());
    EXPECT_FALSE(source->isFloating());
    watcher->cancelTracking();
}

TEST(WorkspaceWiring, DockSwitchSupersedesPendingRestoreAndKeepsClosedFloatingPanel)
{
    Rig rig;
    auto& ws = *rig.ws;
    auto* bin = ws.dockForPanel("Project Bin");
    auto* source = ws.dockForPanel("Source Monitor");
    ASSERT_TRUE(bin && source);
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QSettings normal(dir.filePath("normal.ini"), QSettings::IniFormat);
    QSettings custom(dir.filePath("custom.ini"), QSettings::IniFormat);
    ws.saveDockLayout(normal);
    bin->setFloating(true);
    bin->hide();
    ws.hide();
    ws.saveDockLayout(custom);
    EXPECT_TRUE(custom.value("closedDocks").toStringList().contains("Project Bin"));
    EXPECT_FALSE(custom.value("closedDocks").toStringList().contains("Source Monitor"));
    EXPECT_FALSE(custom.value("floatingDocks/Project Bin/geometry").toByteArray().isEmpty());
    ASSERT_TRUE(ws.restoreDockLayout(normal));
    ws.show();
    ASSERT_TRUE(ws.restoreDockLayout(custom));
    QTest::qWait(50);
    EXPECT_TRUE(bin->isFloating());
    EXPECT_TRUE(bin->isHidden());
    EXPECT_FALSE(source->isHidden());
    ASSERT_TRUE(ws.restoreDockLayout(normal));
    QTest::qWait(30);
    EXPECT_FALSE(bin->isFloating());
    EXPECT_FALSE(bin->isHidden());
}

TEST(WorkspaceWiring, EdgePanelsReturnToTheirSavedHostAndOrder)
{
    Rig rig;
    auto& ws = *rig.ws;
    auto* source = ws.dockForPanel("Source Monitor");
    auto* effects = ws.dockForPanel("Effect Controls");
    auto* bin = ws.dockForPanel("Project Bin");
    ASSERT_TRUE(source && effects && bin);
    auto* host = qobject_cast<QMainWindow*>(source->parentWidget());
    ASSERT_NE(host, nullptr);
    auto* columns = qobject_cast<QSplitter*>(host->parentWidget());
    ASSERT_NE(columns, nullptr);
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QSettings plain(dir.filePath("plain.ini"), QSettings::IniFormat);
    QSettings edges(dir.filePath("edges.ini"), QSettings::IniFormat);
    ws.saveDockLayout(plain);
    const auto original = dockLayoutFingerprint(ws);

    for (auto* dock : {bin, source, effects}) {
        auto* edge = new QMainWindow;
        edge->setObjectName("EdgeColumn");
        edge->setAnimated(false);
        columns->insertWidget(dock == bin ? 0 : columns->count(), edge);
        host->removeDockWidget(dock);
        edge->addDockWidget(Qt::TopDockWidgetArea, dock);
        edge->show();
        dock->show();
    }
    columns->setSizes({260, 720, 260, 360});
    QTest::qWait(25);
    const auto widths = columns->sizes();
    ws.saveDockLayout(edges);
    ASSERT_EQ(edges.value("edgeColumns").toStringList().size(), 3);

    for (int pass = 0; pass < 2; ++pass) {
        SCOPED_TRACE(pass);
        ASSERT_TRUE(ws.restoreDockLayout(plain));
        QTest::qWait(25);
        EXPECT_EQ(columns->count(), 1);
        for (auto* dock : {bin, source, effects}) {
            EXPECT_EQ(dock->parentWidget(), host) << dock->objectName().toStdString();
            EXPECT_NE(host->dockWidgetArea(dock), Qt::NoDockWidgetArea);
        }
        EXPECT_EQ(dockLayoutFingerprint(ws), original);
        ASSERT_TRUE(ws.restoreDockLayout(edges));
        QTest::qWait(25);
        ASSERT_EQ(columns->count(), 4);
        EXPECT_EQ(columns->widget(0), bin->parentWidget());
        EXPECT_EQ(columns->widget(1), host);
        EXPECT_EQ(columns->widget(2), source->parentWidget());
        EXPECT_EQ(columns->widget(3), effects->parentWidget());
        const auto restored = columns->sizes();
        ASSERT_EQ(restored.size(), widths.size());
        for (qsizetype i = 0; i < widths.size(); ++i)
            EXPECT_NEAR(restored[i], widths[i], 2) << "column " << i;
    }
}

TEST(WorkspaceWiring, BuildCreatesTheStockDockLayout)
{
    Rig rig;
    const QString got = dockLayoutFingerprint(*rig.ws);
    // name|host objectName|Qt::DockWidgetArea|tab group|hidden flag.
    // Areas: 1 left, 2 right, 4 top. The Tools column and Audio Meters sit
    // beside the timeline; everything else is the top row.
    const char* expected =
        "Audio Meters||2||shown\n"
        "Captions||4|Color Correction,Effect Controls,Effects,Graphics Editor,History,Library,Properties,Scopes,Tier List|shown\n"
        "Color Correction||4|Captions,Effect Controls,Effects,Graphics Editor,History,Library,Properties,Scopes,Tier List|shown\n"
        "Effect Controls||4|Captions,Color Correction,Effects,Graphics Editor,History,Library,Properties,Scopes,Tier List|shown\n"
        "Effects||4|Captions,Color Correction,Effect Controls,Graphics Editor,History,Library,Properties,Scopes,Tier List|shown\n"
        "Graphics Editor||4|Captions,Color Correction,Effect Controls,Effects,History,Library,Properties,Scopes,Tier List|shown\n"
        "History||4|Captions,Color Correction,Effect Controls,Effects,Graphics Editor,Library,Properties,Scopes,Tier List|shown\n"
        "Library||4|Captions,Color Correction,Effect Controls,Effects,Graphics Editor,History,Properties,Scopes,Tier List|shown\n"
        "Program Monitor||4||shown\n"
        "Project Bin||4||shown\n"
        "Properties||4|Captions,Color Correction,Effect Controls,Effects,Graphics Editor,History,Library,Scopes,Tier List|shown\n"
        "Scopes||4|Captions,Color Correction,Effect Controls,Effects,Graphics Editor,History,Library,Properties,Tier List|shown\n"
        "Source Monitor||4||shown\n"
        "Tier List||4|Captions,Color Correction,Effect Controls,Effects,Graphics Editor,History,Library,Properties,Scopes|shown\n"
        "Tools||1||shown";
    EXPECT_EQ(got.toStdString(), std::string(expected));
}

TEST(WorkspaceWiring, FocusingAClipSelectsItAndBindsEffectControls)
{
    Rig rig;
    emit rig.ws->timelinePanel()->clipSelected(rig.v1Index(), 0);
    QApplication::processEvents();

    EXPECT_EQ(rig.ws->selection().clip, rig.clip);
    EXPECT_EQ(rig.ws->selection().trackIdx, rig.v1Index());
    EXPECT_EQ(rig.ws->selection().clipIdx, 0u);
    // Effect Controls is the front tab of its group: bound on click.
    EXPECT_EQ(rig.ws->effectControlsPanel()->clip(), rig.clip);
}

// Premiere: click an effect in Effect Controls, Ctrl+C, click another clip,
// Ctrl+V -> the EFFECT lands on that clip; the timeline is untouched.
TEST(WorkspaceWiring, CopiedEffectPastesOntoTheNextSelectedClip)
{
    Rig rig;
    auto source = std::make_unique<rt::VideoClip>();
    source->setDuration(48000);
    source->setTimelineIn(96000);
    source->effects().addEffect(rt::createEffect(rt::EffectType::Blur));
    rt::Clip* blurred = rig.v1->addClip(std::move(source));
    rt::Clip* target = rig.clip;
    const size_t clipsBefore = rig.v1->clipCount();
    auto* panel = rig.ws->timelinePanel();
    auto* ec = rig.ws->effectControlsPanel();
    auto selectOnly = [&](rt::Clip* clip) {
        panel->selection().clear();
        panel->selection().selectClip(rt::ClipRef{rig.v1Index(), clip->id()});
        emit panel->selectionChanged();
        QApplication::processEvents();
    };
    auto pressCtrl = [](Qt::Key key) {
        QWidget* to = QApplication::focusWidget();
        ASSERT_NE(to, nullptr);
        QTest::keyClick(to, key, Qt::ControlModifier);
        QApplication::processEvents();
    };

    rig.ws->activateWindow();
    QApplication::setActiveWindow(rig.ws.get());
    selectOnly(blurred);
    ASSERT_EQ(ec->clip(), blurred);
    QLabel* title = nullptr;
    for (auto* label : ec->findChildren<QLabel*>())
        if (label->text() == QStringLiteral("Gaussian Blur") && label->isVisible()) title = label;
    ASSERT_NE(title, nullptr);
    QTest::mouseClick(title, Qt::LeftButton, Qt::NoModifier, QPoint(4, 4));
    QApplication::processEvents();
    ASSERT_TRUE(ec->hasSelectedEffect());

    pressCtrl(Qt::Key_C);
    EXPECT_TRUE(ec->hasCopiedEffect()) << "focus: "
        << (QApplication::focusWidget()
            ? QApplication::focusWidget()->metaObject()->className() : "none");
    EXPECT_TRUE(panel->clipboard().empty());

    selectOnly(target);
    ASSERT_EQ(ec->clip(), target);
    pressCtrl(Qt::Key_V);
    EXPECT_EQ(rig.v1->clipCount(), clipsBefore);
    ASSERT_EQ(target->effects().effectCount(), 1u);
    EXPECT_EQ(target->effects().effect(0).effectType(), rt::EffectType::Blur);
}

TEST(WorkspaceWiring, ColorPanelGradeAppearsInEffectControlsWithoutReselect)
{
    Rig rig;
    auto* panel = rig.ws->timelinePanel();
    auto* ec = rig.ws->effectControlsPanel();
    auto* color = rig.ws->colorGradingPanel();
    ASSERT_NE(color, nullptr);
    panel->selection().selectClip(rt::ClipRef{rig.v1Index(), rig.clip->id()});
    emit panel->selectionChanged();
    QApplication::processEvents();
    ASSERT_EQ(ec->clip(), rig.clip);
    ASSERT_EQ(color->clip(), rig.clip);
    ASSERT_EQ(rig.clip->effects().effectCount(), 0u);
    auto gradeRowShown = [&] {
        for (auto* label : ec->findChildren<QLabel*>())
            if (label->text() == QStringLiteral("Color Grading")) return true;
        return false;
    };
    ASSERT_FALSE(gradeRowShown());

    // A committed edit in the Color panel, as a typed value or a scrub does.
    QDoubleSpinBox* spin = nullptr;
    for (auto* box : color->findChildren<QDoubleSpinBox*>())
        if (box->metaObject()->indexOfSignal("valueCommitted(double,double)") >= 0) {
            spin = box;
            break;
        }
    ASSERT_NE(spin, nullptr);
    const double before = spin->value();
    const double after = before + 10.0 <= spin->maximum() ? before + 10.0 : before - 10.0;
    spin->setValue(after);
    ASSERT_TRUE(QMetaObject::invokeMethod(spin, "valueCommitted",
                                          Q_ARG(double, before), Q_ARG(double, after)));
    QApplication::processEvents();

    ASSERT_EQ(rig.clip->effects().effectCount(), 1u);
    EXPECT_EQ(rig.clip->effects().effect(0).effectType(), rt::EffectType::ColorGrading);
    EXPECT_EQ(ec->clip(), rig.clip);
    EXPECT_TRUE(gradeRowShown());
}

// Switching a section off on one clip must not leak into the next clip's
// first grade (it used to: every later grade had Basic Correction off and
// Exposure, Contrast etc. did nothing).
TEST(WorkspaceWiring, ColorPanelSectionSwitchDoesNotCarryToTheNextClip)
{
    Rig rig;
    auto other = std::make_unique<rt::VideoClip>();
    other->setDuration(48000);
    other->setTimelineIn(96000);
    rt::Clip* second = rig.v1->addClip(std::move(other));
    auto* panel = rig.ws->timelinePanel();
    auto* color = rig.ws->colorGradingPanel();
    ASSERT_NE(color, nullptr);
    auto selectOnly = [&](rt::Clip* clip) {
        panel->selection().clear();
        panel->selection().selectClip(rt::ClipRef{rig.v1Index(), clip->id()});
        emit panel->selectionChanged();
        QApplication::processEvents();
    };
    auto sectionSwitches = [&] {
        std::vector<QToolButton*> switches;
        for (auto* button : color->findChildren<QToolButton*>())
            if (button->isCheckable() && button->text().isEmpty()) switches.push_back(button);
        return switches;
    };
    auto commitEdit = [&] {
        for (auto* box : color->findChildren<QDoubleSpinBox*>())
            if (box->metaObject()->indexOfSignal("valueCommitted(double,double)") >= 0) {
                const double before = box->value();
                const double after = before + 10.0 <= box->maximum() ? before + 10.0 : before - 10.0;
                box->setValue(after);
                QMetaObject::invokeMethod(box, "valueCommitted",
                                          Q_ARG(double, before), Q_ARG(double, after));
                QApplication::processEvents();
                return true;
            }
        return false;
    };

    selectOnly(rig.clip);
    auto switches = sectionSwitches();
    ASSERT_GE(switches.size(), 6u);
    switches[0]->click();   // Basic Correction off on the first clip
    QApplication::processEvents();
    ASSERT_EQ(rig.clip->effects().effectCount(), 1u);
    EXPECT_FALSE(static_cast<rt::ColorGrading&>(rig.clip->effects().effect(0)).basicEnabled());

    selectOnly(second);
    for (auto* button : sectionSwitches()) EXPECT_TRUE(button->isChecked());
    ASSERT_TRUE(commitEdit());
    ASSERT_EQ(second->effects().effectCount(), 1u);
    auto& grade = static_cast<rt::ColorGrading&>(second->effects().effect(0));
    EXPECT_TRUE(grade.basicEnabled());
    EXPECT_TRUE(grade.creativeEnabled());
    EXPECT_TRUE(grade.wheelsEnabled());
    EXPECT_TRUE(grade.curvesEnabled());
    EXPECT_TRUE(grade.hslEnabled());
    EXPECT_TRUE(grade.vignetteEnabled());

    // Back on the first clip, its own switch state shows again.
    selectOnly(rig.clip);
    EXPECT_FALSE(sectionSwitches()[0]->isChecked());
}

// Keyframes on a slowed clip's last frame are selected by dragging past the
// mini-timeline's right edge; the drag ends over another panel, and hover
// focus goes there. Delete must still remove the keyframes, not the clip.
TEST(WorkspaceWiring, DeleteRemovesEndKeyframesNotTheClipWhenFocusDrifts)
{
    Rig rig;
    rig.clip->setSpeed(0.5);
    rig.clip->setDuration(96000);
    rig.clip->positionX().addKeyframe(0, 0.0f);
    rig.clip->positionX().addKeyframe(rig.clip->duration(), 100.0f);
    auto* panel = rig.ws->timelinePanel();
    auto* ec = rig.ws->effectControlsPanel();
    panel->selection().selectClip(rt::ClipRef{rig.v1Index(), rig.clip->id()});
    emit panel->selectionChanged();
    QApplication::processEvents();
    ASSERT_EQ(ec->clip(), rig.clip);

    auto* minitimeline = ec->findChild<rt::KeyframeTimeline*>();
    ASSERT_NE(minitimeline, nullptr);
    ASSERT_TRUE(minitimeline->isVisible());
    auto send = [&](QEvent::Type type, QPoint pos, Qt::MouseButtons buttons) {
        QMouseEvent event(type, QPointF(pos), QPointF(minitimeline->mapToGlobal(pos)),
                          Qt::LeftButton, buttons, Qt::NoModifier);
        QApplication::sendEvent(minitimeline, &event);
        QApplication::processEvents();
    };
    // Marquee from the middle (no keys there) to beyond the right edge.
    const int w = minitimeline->width();
    const int h = minitimeline->height();
    send(QEvent::MouseButtonPress, QPoint(w / 2, 40), Qt::LeftButton);
    send(QEvent::MouseMove, QPoint(w + 40, h - 2), Qt::LeftButton);
    send(QEvent::MouseButtonRelease, QPoint(w + 40, h - 2), Qt::NoButton);
    ASSERT_TRUE(ec->hasSelectedKeyframes());

    // Focus drifted to the timeline (hover), as at the end of that drag.
    panel->setFocus(Qt::MouseFocusReason);
    QApplication::processEvents();
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Delete);
    QApplication::processEvents();

    ASSERT_EQ(rig.v1->clipCount(), 1u) << "Delete removed the clip";
    ASSERT_EQ(rig.clip->positionX().keyframeCount(), 1u);
    EXPECT_EQ(rig.clip->positionX().keyframe(0).time, 0);

    // A click in another panel makes that panel the target again.
    send(QEvent::MouseButtonPress, QPoint(w / 2, 40), Qt::LeftButton);  // key at 0
    send(QEvent::MouseMove, QPoint(-40, h - 2), Qt::LeftButton);
    send(QEvent::MouseButtonRelease, QPoint(-40, h - 2), Qt::NoButton);
    ASSERT_TRUE(ec->hasSelectedKeyframes());
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      QPoint(panel->width() - 5, panel->height() - 5));
    QApplication::processEvents();
    EXPECT_FALSE(ec->hasSelectedKeyframes());
    EXPECT_EQ(rig.clip->positionX().keyframeCount(), 1u);
}

TEST(WorkspaceWiring, SelectingOneClipBindsEveryClipPanelAndDeselectClears)
{
    Rig rig;
    auto* panel = rig.ws->timelinePanel();
    panel->selection().selectClip(rt::ClipRef{rig.v1Index(), rig.clip->id()});
    emit panel->selectionChanged();
    QApplication::processEvents();

    EXPECT_EQ(rig.ws->selection().clip, rig.clip);
    EXPECT_EQ(rig.ws->effectControlsPanel()->clip(), rig.clip);
    EXPECT_EQ(rig.ws->propertiesPanel()->clip(), rig.clip);
    if (rig.ws->colorGradingPanel())
        EXPECT_EQ(rig.ws->colorGradingPanel()->clip(), rig.clip);

    panel->selection().clear();
    emit panel->selectionChanged();
    QApplication::processEvents();

    EXPECT_EQ(rig.ws->selection().clip, nullptr);
    EXPECT_EQ(rig.ws->effectControlsPanel()->clip(), nullptr);
    EXPECT_EQ(rig.ws->propertiesPanel()->clip(), nullptr);
    if (rig.ws->colorGradingPanel())
        EXPECT_EQ(rig.ws->colorGradingPanel()->clip(), nullptr);
}

TEST(WorkspaceWiring, MovingThePlayheadSeeksAndUpdatesTheTimecode)
{
    Rig rig;
    emit rig.ws->timelinePanel()->playheadMoved(48000);
    QApplication::processEvents();

    EXPECT_EQ(rig.playback.currentTick(), 48000);
    const QString expectedTc = QString::fromStdString(
        rig.ws->timelinePanel()->layoutEngine().formatTimecode(48000));
    bool found = false;
    for (QLabel* label : rig.ws->findChildren<QLabel*>())
        if (label->text() == expectedTc) found = true;
    EXPECT_TRUE(found) << "no timecode label reads " << expectedTc.toStdString();
}

TEST(WorkspaceWiring, InAndOutPointsReachTheProgramMonitor)
{
    Rig rig;
    auto* mini = rig.ws->programMonitor()->miniTimeline();
    ASSERT_NE(mini, nullptr);

    rig.playback.seekTo(24000);
    rig.ws->setInPoint();
    rig.playback.seekTo(36000);
    rig.ws->setOutPoint();
    EXPECT_EQ(rig.seq0->inPoint(), 24000);
    EXPECT_EQ(rig.seq0->outPoint(), 36000);
    EXPECT_EQ(mini->inPoint(), rig.seq0->inPoint());
    EXPECT_EQ(mini->outPoint(), rig.seq0->outPoint());

    rig.ws->clearInOut();
    EXPECT_EQ(rig.seq0->inPoint(), -1);
    EXPECT_FALSE(mini->hasInPoint());
    EXPECT_FALSE(mini->hasOutPoint());
}

namespace {
// A Graphic clip right after the rig's video clip on V1 (clip index 1).
rt::Clip* addGraphicClip(Rig& rig)
{
    auto g = std::make_unique<rt::GraphicClip>();
    g->setTimelineIn(48000);
    g->setDuration(48000);
    return rig.v1->addClip(std::move(g));
}

// The front tab of its group. Tabs behind it still report isVisible().
bool dockInFront(const Rig& rig, const QString& name)
{
    QDockWidget* dock = rig.ws->dockForPanel(name);
    return dock && !dock->visibleRegion().isEmpty();
}
} // namespace

// A click emits selectionChanged, then clipSelected; the S-split re-focus
// emits clipSelected alone. As in Premiere, every clip panel follows the
// focused clip, even one whose dock is closed (opened later, it shows the
// current clip), and the editor for the clip's kind comes to the front.
TEST(WorkspaceWiring, FocusingAClipBindsEveryPanelEvenClosedOnes)
{
    Rig rig;
    rt::Clip* graphic = addGraphicClip(rig);
    auto* panel = rig.ws->timelinePanel();
    ASSERT_TRUE(dockInFront(rig, QStringLiteral("Effect Controls")));

    emit panel->clipSelected(rig.v1Index(), 1);
    QApplication::processEvents();
    EXPECT_EQ(rig.ws->selection().clip, graphic);
    EXPECT_EQ(rig.ws->selection().clipIdx, 1u);
    EXPECT_EQ(rig.ws->graphicsEditorPanel()->clip(), graphic);
    EXPECT_EQ(rig.ws->effectControlsPanel()->clip(), graphic);
    EXPECT_EQ(rig.ws->propertiesPanel()->clip(), graphic);
    EXPECT_EQ(rig.ws->colorGradingPanel()->clip(), graphic);
    EXPECT_TRUE(dockInFront(rig, QStringLiteral("Graphics Editor")));

    for (const char* name : {"Effect Controls", "Properties", "Color Correction"})
        rig.ws->dockForPanel(QString::fromLatin1(name))->close();
    QApplication::processEvents();
    emit panel->clipSelected(rig.v1Index(), 0);
    QApplication::processEvents();
    EXPECT_EQ(rig.ws->selection().clip, rig.clip);
    EXPECT_EQ(rig.ws->effectControlsPanel()->clip(), rig.clip);
    EXPECT_EQ(rig.ws->propertiesPanel()->clip(), rig.clip);
    EXPECT_EQ(rig.ws->colorGradingPanel()->clip(), rig.clip);
    // The raise re-opens Effect Controls; binding alone opens nothing.
    EXPECT_TRUE(rig.ws->dockForPanel(QStringLiteral("Effect Controls"))->isVisible());
    EXPECT_FALSE(rig.ws->dockForPanel(QStringLiteral("Properties"))->isVisible());
}

// The clip context menu's "Properties...": like Premiere's clip Properties,
// it shows that clip's properties, whatever kind of clip it is.
TEST(WorkspaceWiring, ClipPropertiesBringsThePropertiesPanelToTheFront)
{
    Rig rig;
    auto* panel = rig.ws->timelinePanel();
    ASSERT_TRUE(dockInFront(rig, QStringLiteral("Effect Controls")));

    emit panel->clipPropertiesRequested(rig.v1Index(), 0);
    QApplication::processEvents();
    EXPECT_EQ(rig.ws->selection().clip, rig.clip);
    EXPECT_EQ(rig.ws->propertiesPanel()->clip(), rig.clip);
    EXPECT_TRUE(dockInFront(rig, QStringLiteral("Properties")));
}

TEST(WorkspaceWiring, SelectingOneClipBindsEveryPanelAndRaisesItsEditor)
{
    Rig rig;
    rt::Clip* graphic = addGraphicClip(rig);
    auto* panel = rig.ws->timelinePanel();

    panel->selection().selectClip(rt::ClipRef{rig.v1Index(), graphic->id()});
    emit panel->selectionChanged();
    QApplication::processEvents();
    EXPECT_EQ(rig.ws->selection().clip, graphic);
    EXPECT_EQ(rig.ws->selection().clipIdx, 1u);
    EXPECT_EQ(rig.ws->effectControlsPanel()->clip(), graphic);
    EXPECT_EQ(rig.ws->graphicsEditorPanel()->clip(), graphic);
    EXPECT_EQ(rig.ws->colorGradingPanel()->clip(), graphic);
    EXPECT_EQ(rig.ws->propertiesPanel()->clip(), graphic);
    EXPECT_TRUE(dockInFront(rig, QStringLiteral("Graphics Editor")));

    panel->selection().clear();
    panel->selection().selectClip(rt::ClipRef{rig.v1Index(), rig.clip->id()});
    emit panel->selectionChanged();
    QApplication::processEvents();
    EXPECT_EQ(rig.ws->effectControlsPanel()->clip(), rig.clip);
    EXPECT_EQ(rig.ws->propertiesPanel()->clip(), rig.clip);
    EXPECT_TRUE(dockInFront(rig, QStringLiteral("Effect Controls")));
}

TEST(WorkspaceWiring, UndoingTheSelectedClipsAdditionReleasesEveryClipPanel)
{
    Rig rig;
    auto g = std::make_unique<rt::GraphicClip>();
    g->setTimelineIn(48000);
    g->setDuration(48000);
    rt::Clip* graphic = g.get();
    ASSERT_TRUE(rig.edits.execute(
        *rig.seq0, std::make_unique<rt::AddClipCommand>(rig.v1, std::move(g))));
    auto* panel = rig.ws->timelinePanel();
    panel->selection().selectClip(rt::ClipRef{rig.v1Index(), graphic->id()});
    emit panel->selectionChanged();
    QApplication::processEvents();
    ASSERT_EQ(rig.ws->graphicsEditorPanel()->clip(), graphic);

    rig.stack.undo();
    rig.ws->refreshAfterUndoRedo();
    QApplication::processEvents();
    EXPECT_EQ(rig.ws->selection().clip, nullptr);
    EXPECT_EQ(rig.ws->effectControlsPanel()->clip(), nullptr);
    EXPECT_EQ(rig.ws->graphicsEditorPanel()->clip(), nullptr);
    EXPECT_EQ(rig.ws->colorGradingPanel()->clip(), nullptr);
    EXPECT_EQ(rig.ws->propertiesPanel()->clip(), nullptr);
}

// The snap toggle used to be connected to the toolbar's FIRST tool button
// (Nest): the Snap button did nothing and Nest off turned snapping off.
TEST(WorkspaceWiring, ToolbarSnapButtonTogglesSnappingAndFollowsTheNKey)
{
    Rig rig;
    auto* toolbar = rig.ws->findChild<QWidget*>(QStringLiteral("timelineToolbar"));
    ASSERT_NE(toolbar, nullptr);
    QToolButton* snap = nullptr;
    QToolButton* nest = nullptr;
    for (QToolButton* b : toolbar->findChildren<QToolButton*>()) {
        if (b->toolTip().startsWith(QStringLiteral("Snap"))) snap = b;
        if (b->toolTip().startsWith(QStringLiteral("Insert or overwrite"))) nest = b;
    }
    ASSERT_NE(snap, nullptr);
    ASSERT_NE(nest, nullptr);
    rt::TimelinePanel* panel = rig.ws->timelinePanel();
    ASSERT_TRUE(panel->snapEngine().isEnabled());

    snap->click();
    EXPECT_FALSE(snap->isChecked());
    EXPECT_FALSE(panel->snapEngine().isEnabled());
    snap->click();
    EXPECT_TRUE(panel->snapEngine().isEnabled());

    nest->click();
    EXPECT_TRUE(panel->nestSequencesEnabled());
    EXPECT_TRUE(panel->snapEngine().isEnabled());
    nest->click();
    EXPECT_FALSE(panel->nestSequencesEnabled());
    EXPECT_TRUE(panel->snapEngine().isEnabled());

    // N (Toggle Snapping) switches it off; the button follows.
    QKeyEvent press(QEvent::KeyPress, Qt::Key_N, Qt::NoModifier);
    QApplication::sendEvent(rig.ws.get(), &press);
    EXPECT_FALSE(panel->snapEngine().isEnabled());
    EXPECT_FALSE(snap->isChecked());
    QKeyEvent pressAgain(QEvent::KeyPress, Qt::Key_N, Qt::NoModifier);
    QApplication::sendEvent(rig.ws.get(), &pressAgain);
    EXPECT_TRUE(panel->snapEngine().isEnabled());
    EXPECT_TRUE(snap->isChecked());
}

TEST(WorkspaceWiring, SequenceTabsFollowTheOpenSequences)
{
    Rig rig;
    QTabBar* tabs = rig.sequenceTabs();
    ASSERT_NE(tabs, nullptr);
    // A new project opens only its first sequence.
    ASSERT_EQ(tabs->count(), 1);
    EXPECT_EQ(tabs->tabText(0), QStringLiteral("Sequence 01"));

    rig.ws->openSequenceTab(1);
    rig.ws->refreshSequenceTabs();
    ASSERT_EQ(tabs->count(), 2);
    EXPECT_EQ(tabs->tabText(1), QStringLiteral("Sequence 02"));
    EXPECT_EQ(rig.project.openSequenceIndices(), (std::vector<size_t>{0, 1}));

    std::vector<size_t> changed;
    QObject::connect(rig.ws.get(), &rt::TimelineWorkspace::sequenceTabChanged,
                     [&](size_t index) { changed.push_back(index); });
    tabs->setCurrentIndex(1);
    EXPECT_EQ(changed, (std::vector<size_t>{1}));

    // Renaming a sequence relabels its tab without a rebuild.
    rig.seq1->setName("Renamed");
    rig.ws->refreshSequenceTabs();
    EXPECT_EQ(tabs->tabText(1), QStringLiteral("Renamed"));
}

TEST(WorkspaceWiring, DuplicateInTheProjectBinLeavesTheTimelineSelectionAlone)
{
    Rig rig;
    auto* bin = rig.ws->projectBin();
    ASSERT_NE(bin, nullptr);
    bin->setProject(&rig.project);
    bin->setCommandStack(&rig.stack);
    bin->refreshSequences();
    auto* tree = bin->findChild<rt::MediaDragTreeWidget*>();
    ASSERT_NE(tree, nullptr);
    QTreeWidgetItem* row = nullptr;
    for (QTreeWidgetItemIterator it(tree); *it; ++it) {
        if ((*it)->data(0, Qt::UserRole + 3).toBool() &&
            (*it)->data(0, Qt::UserRole + 4).toULongLong() == 1) {
            row = *it;
            break;
        }
    }
    ASSERT_NE(row, nullptr);
    tree->setCurrentItem(row);
    rig.ws->timelinePanel()->selection().selectClip({rig.v1Index(), rig.clip->id()});
    auto* dock = rig.ws->dockForPanel(QStringLiteral("Project Bin"));
    ASSERT_NE(dock, nullptr);
    dock->show();
    dock->raise();
    QApplication::setActiveWindow(rig.ws.get());
    bin->setFocus(Qt::OtherFocusReason);
    QApplication::processEvents();
    auto* focus = QApplication::focusWidget();
    ASSERT_TRUE(focus == bin || bin->isAncestorOf(focus));
    QTest::keyClick(focus, Qt::Key_D, Qt::ControlModifier);
    ASSERT_EQ(rig.project.sequenceCount(), 3u);
    ASSERT_EQ(rig.stack.undoCount(), 1u);
    auto* copy = rig.project.sequence(2);
    EXPECT_EQ(rig.v1->clipCount(), 1u);
    ASSERT_TRUE(rig.stack.undo());
    EXPECT_EQ(rig.project.sequenceCount(), 2u);
    ASSERT_TRUE(rig.stack.redo());
    EXPECT_EQ(rig.project.sequence(2), copy);
}

TEST(WorkspaceWiring, NestRestoresOriginalObjectsAndReplaysChildEditsAcrossSequenceSwitches)
{
    Rig rig;
    auto* panel = rig.ws->timelinePanel();
    auto* audio = rig.seq0->addAudioTrack("Dialogue");
    auto recording = std::make_unique<rt::AudioClip>();
    recording->setDuration(48000);
    auto* originalAudio = audio->addClip(std::move(recording));
    const auto audioIndex = rig.seq0->trackCount() - 1;
    ASSERT_EQ(rig.seq0->track(audioIndex), audio);
    const auto originalId = rig.clip->id();
    panel->nestSelectedClips({{rig.v1Index(), originalId}, {audioIndex, originalAudio->id()}},
                             QStringLiteral("Linked take"));
    ASSERT_EQ(rig.stack.undoCount(), 1u);
    ASSERT_EQ(rig.project.sequenceCount(), 3u);
    auto* child = rig.project.sequence(2);
    const auto childId = child->id();
    ASSERT_GE(child->trackCount(), 2u);
    ASSERT_EQ(child->track(0)->clipCount(), 1u);
    auto* inner = child->track(0)->clip(0);
    auto* videoNest = dynamic_cast<rt::SequenceClip*>(rig.v1->clip(0));
    auto* audioNest = dynamic_cast<rt::SequenceClip*>(audio->clip(0));
    ASSERT_NE(videoNest, nullptr);
    ASSERT_NE(audioNest, nullptr);
    EXPECT_EQ(videoNest->sequenceId(), childId);
    EXPECT_EQ(audioNest->sequenceId(), childId);
    EXPECT_NE(videoNest->groupId(), 0u);
    EXPECT_EQ(videoNest->groupId(), audioNest->groupId());
    const auto wrapperId = videoNest->id();
    ASSERT_TRUE(rig.edits.edit("Trim inside nest", *child, [&] { inner->setDuration(24000); }));

    // Undoing from another open tab must still edit the original parent.
    rig.ws->openSequenceTab(1);
    rig.project.setActiveSequence(1);
    rig.ws->setTimeline(rig.seq1);
    for (int cycle = 0; cycle < 3; ++cycle) {
        SCOPED_TRACE(cycle);
        ASSERT_TRUE(rig.stack.undo());
        EXPECT_EQ(inner->duration(), 48000);
        ASSERT_TRUE(rig.stack.undo());
        ASSERT_EQ(rig.project.sequenceCount(), 2u);
        EXPECT_EQ(rig.v1->clip(0), rig.clip);
        EXPECT_EQ(rig.v1->clip(0)->id(), originalId);
        EXPECT_EQ(audio->clip(0), originalAudio);
        EXPECT_EQ(rig.ws->timeline(), rig.seq1);
        const auto removed = rig.ws->publishedSnapshot();
        ASSERT_TRUE(removed);
        EXPECT_EQ(removed->sequences.size(), 2u);
        ASSERT_TRUE(rig.stack.redo());
        ASSERT_EQ(rig.project.sequence(2), child);
        EXPECT_EQ(child->id(), childId);
        EXPECT_EQ(child->track(0)->clip(0), inner);
        ASSERT_EQ(rig.v1->clip(0), videoNest);
        EXPECT_EQ(videoNest->id(), wrapperId);
        EXPECT_EQ(audio->clip(0), audioNest);
        ASSERT_TRUE(rig.stack.redo());
        EXPECT_EQ(inner->duration(), 24000);
        const auto restored = rig.ws->publishedSnapshot();
        ASSERT_TRUE(restored && restored->sequenceAt(2));
        EXPECT_EQ(restored->sequenceAt(2)->track(0)->clip(0)->duration(), 24000);
    }
}

TEST(WorkspaceWiring, UndoWhileTheNestIsOpenRebindsItsParentAndRedoReopensItsTab)
{
    Rig rig;
    const auto id = rig.clip->id();
    rig.ws->timelinePanel()->nestSelectedClips({{rig.v1Index(), id}}, "Close-up");
    auto* child = rig.project.sequence(2);
    ASSERT_NE(child, nullptr);
    auto* tabs = rig.sequenceTabs();
    ASSERT_NE(tabs, nullptr);
    for (int pass = 0; pass < 3; ++pass) {
        SCOPED_TRACE(pass);
        rig.ws->openSequenceTab(2);
        rig.project.setActiveSequence(2);
        rig.ws->setTimeline(child);
        rig.playback.setTimeline(child);
        rig.ws->refreshSequenceTabs();
        ASSERT_EQ(tabs->count(), 2);
        EXPECT_EQ(tabs->tabText(tabs->currentIndex()), QStringLiteral("Close-up"));
        ASSERT_TRUE(rig.stack.undo());
        EXPECT_EQ(rig.ws->timeline(), rig.seq0);
        EXPECT_EQ(rig.project.timeline(), rig.seq0);
        EXPECT_EQ(rig.edits.activeSequence(), rig.seq0);
        EXPECT_EQ(rig.v1->clip(0), rig.clip);
        ASSERT_EQ(tabs->count(), 1);
        EXPECT_EQ(tabs->tabText(0), QStringLiteral("Sequence 01"));
        EXPECT_EQ(rig.project.openSequenceIndices(), (std::vector<size_t>{0}));
        ASSERT_TRUE(rig.stack.redo());
        ASSERT_EQ(rig.project.sequence(2), child);
        EXPECT_EQ(rig.project.openSequenceIndices(), (std::vector<size_t>{0, 2}));
        ASSERT_EQ(tabs->count(), 2);
        EXPECT_EQ(tabs->tabText(1), QStringLiteral("Close-up"));
    }
}

TEST(WorkspaceWiring, CyclicNestDropInsertAndMixedPasteLeaveTimelineAndHistoryUntouched)
{
    Rig rig;
    // B -> C -> A. Any attempt to put B into A would close the cycle.
    auto* c = rig.project.addSequence("C");
    auto addReference = [](rt::Timeline* parent, size_t index, rt::Timeline* child) {
        auto clip = std::make_unique<rt::SequenceClip>();
        clip->setSequenceReference(index, child->id());
        clip->setDuration(48000);
        return parent->track(0)->addClip(std::move(clip));
    };
    addReference(rig.seq1, 2, c);
    addReference(c, 0, rig.seq0);
    ASSERT_TRUE(rig.project.refreshSequenceReferences());
    auto* panel = rig.ws->timelinePanel();
    const auto tracks = rig.seq0->trackCount();
    panel->sequenceDropped(0, 0, rig.v1Index());
    panel->sequenceDropped(1, 0, rig.v1Index());
    rig.ws->nestSequence(1, "Sequence 02");
    EXPECT_EQ(rig.stack.undoCount(), 0u);
    ASSERT_EQ(rig.v1->clip(0), rig.clip);

    // A clipboard containing one illegal reference must reject the whole paste.
    auto* source = rig.project.addSequence("Clipboard");
    auto* nested = addReference(source, 1, rig.seq1);
    auto plain = std::make_unique<rt::VideoClip>();
    plain->setTimelineIn(48000);
    plain->setDuration(48000);
    auto* ordinary = source->track(0)->addClip(std::move(plain));
    rt::SelectionSet selection;
    selection.selectClip({0, nested->id()});
    selection.selectClip({0, ordinary->id()}, true);
    rt::EditOperations::copySelection(*source, selection, panel->mutableClipboard());
    ASSERT_FALSE(panel->clipboard().empty());
    EXPECT_FALSE(panel->makePasteCommand(0));
    EXPECT_FALSE(rt::EditOperations::pasteInsert(*rig.seq0, panel->clipboard(), 0));
    EXPECT_EQ(rig.seq0->trackCount(), tracks);
    EXPECT_EQ(rig.v1->clipCount(), 1u);
    EXPECT_EQ(rig.v1->clip(0), rig.clip);
    EXPECT_EQ(rig.stack.undoCount(), 0u);
}

TEST(WorkspaceWiring, NestRejectsLockedAndUnresolvedSelectionsAsOneEdit)
{
    Rig rig;
    auto* panel = rig.ws->timelinePanel();
    const auto id = rig.clip->id();
    rig.v1->setLocked(true);
    panel->nestSelectedClips({{rig.v1Index(), id}}, "Locked");
    rig.v1->setLocked(false);
    ASSERT_EQ(rig.stack.undoCount(), 0u);
    auto missing = std::make_unique<rt::SequenceClip>();
    missing->setSequenceIndex(99);
    missing->setTimelineIn(48000);
    missing->setDuration(48000);
    auto* dangling = rig.v1->addClip(std::move(missing));
    panel->nestSelectedClips({{rig.v1Index(), id}, {rig.v1Index(), dangling->id()}}, "Invalid");
    EXPECT_EQ(rig.stack.undoCount(), 0u);
    EXPECT_EQ(rig.project.sequenceCount(), 2u);
    EXPECT_EQ(rig.v1->clip(0), rig.clip);
    EXPECT_EQ(rig.v1->clip(1), dangling);
}

TEST(WorkspaceWiring, SequenceDropAndInsertKeepTargetAcrossSiblingRemovalAndRedo)
{
    Rig rig;
    auto* child = rig.project.addSequence("C");
    auto* sibling = rig.project.addSequence("D");
    ASSERT_NE(child, sibling);
    auto* panel = rig.ws->timelinePanel();
    panel->sequenceDropped(2, 48000, rig.v1Index(), -1, -1, rt::TimelinePanel::DragVideoOnly);
    auto* dropped = dynamic_cast<rt::SequenceClip*>(rig.v1->clip(1));
    ASSERT_NE(dropped, nullptr);
    ASSERT_EQ(dropped->sequenceId(), child->id());
    ASSERT_TRUE(rig.stack.undo());
    auto parked = rig.project.extractSequence(1);
    ASSERT_NE(parked, nullptr);
    ASSERT_TRUE(rig.stack.redo());
    ASSERT_EQ(rig.v1->clip(1), dropped);
    EXPECT_EQ(dropped->sequenceIndex(), 1u);
    EXPECT_EQ(rig.project.sequence(dropped->sequenceIndex()), child);
    for (size_t i = 0; i < rig.seq0->trackCount(); ++i)
        rig.seq0->track(i)->setTargeted(rig.seq0->track(i) == rig.v1);
    rig.playback.seekTo(48000 + dropped->duration());
    rig.ws->nestSequence(1, "C");
    ASSERT_EQ(rig.stack.undoCount(), 2u);
    rt::SequenceClip* inserted = nullptr;
    for (size_t i = 0; i < rig.v1->clipCount(); ++i)
        if (auto* c = dynamic_cast<rt::SequenceClip*>(rig.v1->clip(i)); c && c != dropped)
            inserted = c;
    ASSERT_NE(inserted, nullptr);
    EXPECT_EQ(inserted->sequenceId(), child->id());
    EXPECT_EQ(inserted->sequenceIndex(), 1u);
}

namespace {

/// The tracks that take clips of this type, top to bottom.
std::vector<rt::Track*> clipTracks(rt::Timeline& timeline, rt::TrackType type)
{
    std::vector<rt::Track*> tracks;
    for (size_t i = 0; i < timeline.trackCount(); ++i) {
        rt::Track* track = timeline.track(i);
        if (track->type() == type && !track->isDivider() && !track->isCaptionTrack())
            tracks.push_back(track);
    }
    return tracks;
}

// What the timeline reports for a drop above all video or below all audio.
constexpr size_t kDropAboveVideo = SIZE_MAX - 1, kDropBelowAudio = SIZE_MAX - 2;

} // namespace

TEST(WorkspaceWiring, DroppedFilesMakeTheTracksTheyNeed)
{
    using rt::TrackType;
    for (const bool withUndo : {true, false}) {
        SCOPED_TRACE(withUndo ? "with undo" : "without an undo history");
        Rig rig;
        if (!withUndo) rig.ws->setCommandStack(nullptr);
        auto& timeline = *rig.seq0;
        for (const TrackType type : {TrackType::Video, TrackType::Audio})
            for (rt::Track* track : clipTracks(timeline, type)) track->setHeight(44.0f);
        const auto count = [&](TrackType type) { return clipTracks(timeline, type).size(); };
        const size_t video = count(TrackType::Video), audio = count(TrackType::Audio);
        auto* panel = rig.ws->timelinePanel();

        panel->mediaDropped("C:/none/still.png", 0, 96000, kDropAboveVideo);
        ASSERT_EQ(count(TrackType::Video), video + 1);
        rt::Track* top = clipTracks(timeline, TrackType::Video).front();
        EXPECT_NE(top, rig.v1);
        EXPECT_FLOAT_EQ(top->height(), 44.0f) << "a new track takes over its neighbours' height";
        ASSERT_EQ(top->clipCount(), 1u);
        ASSERT_NE(dynamic_cast<rt::VideoClip*>(top->clip(0)), nullptr);
        EXPECT_EQ(top->clip(0)->timelineIn(), 96000);
        EXPECT_EQ(top->clip(0)->label(), "still");

        panel->mediaDropped("C:/none/sound.wav", 0, 48000, kDropBelowAudio);
        ASSERT_EQ(count(TrackType::Audio), audio + 1);
        rt::Track* bottom = clipTracks(timeline, TrackType::Audio).back();
        EXPECT_FLOAT_EQ(bottom->height(), 44.0f);
        ASSERT_EQ(bottom->clipCount(), 1u);
        ASSERT_NE(dynamic_cast<rt::AudioClip*>(bottom->clip(0)), nullptr);
        EXPECT_EQ(bottom->clip(0)->timelineIn(), 48000);
        if (!withUndo) continue;

        // From the Source Monitor, with in and out points.
        panel->mediaDroppedWithRegion("C:/none/part.png", 0, 0, kDropAboveVideo, 1000, 49000);
        ASSERT_EQ(count(TrackType::Video), video + 2);
        top = clipTracks(timeline, TrackType::Video).front();
        EXPECT_FLOAT_EQ(top->height(), 44.0f);
        ASSERT_EQ(top->clipCount(), 1u);
        EXPECT_EQ(top->clip(0)->sourceIn(), 1000);
        EXPECT_EQ(top->clip(0)->duration(), 48000);

        while (rig.stack.undo()) {}
        EXPECT_EQ(count(TrackType::Video), video);
        EXPECT_EQ(count(TrackType::Audio), audio);
        ASSERT_TRUE(rig.stack.redo());
        ASSERT_EQ(count(TrackType::Video), video + 1);
        EXPECT_EQ(clipTracks(timeline, TrackType::Video).front()->clipCount(), 1u);
    }
}

TEST(WorkspaceWiring, DroppedCharacterVideosKnowTheirCharacter)
{
    Rig rig;
    auto* panel = rig.ws->timelinePanel();
    const QString folder = "C:/none/assets/converted/prores/Modernia/default/";
    const auto expectModernia = [&](const char* label, bool talking) {
        const auto* clip = dynamic_cast<rt::VideoClip*>(rig.v1->clip(rig.v1->clipCount() - 1));
        ASSERT_NE(clip, nullptr);
        EXPECT_EQ(clip->label(), label);
        EXPECT_EQ(clip->characterName(), "Modernia");
        EXPECT_EQ(clip->outfit(), "default");
        EXPECT_EQ(clip->animationName(), "idle");
        EXPECT_EQ(clip->isTalking(), talking);
        EXPECT_EQ(clip->videoMutePath(), (folder + "idle.mov").toStdString());
        EXPECT_EQ(clip->videoTalkPath(), (folder + "idle_talk.mov").toStdString());
    };
    panel->mediaDropped(folder + "idle_talk.mov", 0, 480000, rig.v1Index());
    expectModernia("Modernia - idle", true);
    panel->mediaDropped(folder + "idle.mov", 0, 960000, rig.v1Index());
    expectModernia("Modernia - idle", false);
    panel->mediaDroppedWithRegion(folder + "idle.mov", 0, 1440000, rig.v1Index(), 0, 48000);
    expectModernia("Modernia", false);
    panel->mediaDroppedWithRegion(folder + "idle_talk.mov", 0, 1920000, rig.v1Index(), 0, 48000);
    expectModernia("Modernia", true);
    EXPECT_EQ(rig.v1->clipCount(), 5u);

    // The characters that come with the app are known by their file names.
    const auto& [file, character] = *rt::videoCharacterFiles().begin();
    const QString path = "C:/none/" + QString::fromStdString(file);
    for (const bool region : {false, true}) {
        SCOPED_TRACE(region ? "with in and out points" : "whole file");
        if (region) panel->mediaDroppedWithRegion(path, 0, 2880000, rig.v1Index(), 0, 48000);
        else        panel->mediaDropped(path, 0, 2400000, rig.v1Index());
        const auto* clip = dynamic_cast<rt::VideoClip*>(rig.v1->clip(rig.v1->clipCount() - 1));
        ASSERT_NE(clip, nullptr);
        EXPECT_EQ(clip->label(), character.charName);
        EXPECT_EQ(clip->characterName(), character.charName);
        EXPECT_EQ(clip->videoMutePath(), character.mutePath);
        EXPECT_EQ(clip->videoTalkPath(), character.talkPath);
    }
}

TEST(WorkspaceWiring, ADroppedSpineAnimationIsNamedAfterIt)
{
    Rig rig;
    rig.ws->timelinePanel()->mediaDropped("spine:Modernia|default|0|idle", 0, 480000, rig.v1Index());
    const auto* clip = dynamic_cast<rt::SpineClip*>(rig.v1->clip(rig.v1->clipCount() - 1));
    ASSERT_NE(clip, nullptr);
    EXPECT_EQ(clip->label(), "Modernia - idle");
    EXPECT_EQ(clip->timelineIn(), 480000);
}

TEST(WorkspaceWiring, DroppingAFileWithoutAProjectOffersToMakeOne)
{
    Rig rig;
    rig.ws->setProject(nullptr);
    QSignalSpy wanted(rig.ws.get(), &rt::TimelineWorkspace::requestNewProjectForMedia);
    auto* panel = rig.ws->timelinePanel();
    for (const bool fromExplorer : {false, true}) {
        SCOPED_TRACE(fromExplorer ? "from Explorer" : "from the project panel");
        for (const auto answer : {QMessageBox::Cancel, QMessageBox::Yes}) {
            wanted.clear();
            QString question;
            QTimer::singleShot(0, [&] {
                auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                ASSERT_NE(box, nullptr);
                question = box->text();
                box->button(answer)->click();
            });
            if (fromExplorer) panel->externalFileDropped("C:/none/shot.mp4", 480, 2);
            else              panel->mediaDropped("C:/none/shot.mp4", 0, 480, 2);
            EXPECT_TRUE(question.contains("shot.mp4")) << question.toStdString();
            EXPECT_TRUE(question.contains("Unknown")) << question.toStdString();
            ASSERT_EQ(wanted.size(), answer == QMessageBox::Yes ? 1 : 0);
            if (wanted.isEmpty()) continue;
            EXPECT_EQ(wanted[0][0].toString(), "C:/none/shot.mp4");
            EXPECT_EQ(wanted[0][1].toLongLong(), 480);
            EXPECT_EQ(wanted[0][2].toULongLong(), 2u);
        }
    }
    EXPECT_EQ(rig.v1->clipCount(), 1u);
}

TEST(WorkspaceWiring, RecordedEditsAndUndoReachTheRenderSnapshot)
{
    Rig rig;
    auto countClips = [](const rt::RenderSnapshot& snap) {
        size_t n = 0;
        for (size_t i = 0; i < snap.timeline->trackCount(); ++i)
            n += snap.timeline->track(i)->clipCount();
        return n;
    };
    auto before = rig.ws->publishedSnapshot();
    ASSERT_TRUE(before && before->timeline);
    EXPECT_EQ(countClips(*before), 1u);

    rt::SelectionSet selection;
    selection.selectClip(rt::ClipRef{rig.v1Index(), rig.clip->id()});
    ASSERT_TRUE(rig.edits.execute(
        *rig.seq0, rt::EditOperations::deleteSelection(*rig.seq0, selection)));
    auto afterDelete = rig.ws->publishedSnapshot();
    ASSERT_TRUE(afterDelete && afterDelete->timeline);
    EXPECT_EQ(countClips(*afterDelete), 0u);

    rig.stack.undo();
    auto afterUndo = rig.ws->publishedSnapshot();
    ASSERT_TRUE(afterUndo && afterUndo->timeline);
    EXPECT_EQ(countClips(*afterUndo), 1u);
}

TEST(WorkspaceWiring, AnEditToTheOtherSequenceReachesItsSnapshotCopy)
{
    Rig rig;
    rt::Track* other = rig.seq1->addVideoTrack("V1");
    auto c = std::make_unique<rt::VideoClip>();
    c->setDuration(48000);
    rt::Clip* otherClip = other->addClip(std::move(c));
    rig.ws->markSnapshotDirty(/*allSequences=*/true);
    auto clipsIn = [](const rt::RenderSnapshot& snap, size_t index) {
        size_t n = 0;
        const rt::Timeline* seq = snap.sequenceAt(index);
        for (size_t i = 0; seq && i < seq->trackCount(); ++i)
            n += seq->track(i)->clipCount();
        return n;
    };
    auto before = rig.ws->publishedSnapshot();
    ASSERT_TRUE(before);
    ASSERT_EQ(before->sequences.size(), 2u);
    EXPECT_EQ(clipsIn(*before, 1), 1u);

    // Sequence 01 stays open; the edit names Sequence 02.
    size_t otherIndex = 0;
    while (otherIndex < rig.seq1->trackCount() && rig.seq1->track(otherIndex) != other)
        ++otherIndex;
    rt::SelectionSet selection;
    selection.selectClip(rt::ClipRef{otherIndex, otherClip->id()});
    ASSERT_TRUE(rig.edits.execute(
        *rig.seq1, rt::EditOperations::deleteSelection(*rig.seq1, selection)));
    auto afterDelete = rig.ws->publishedSnapshot();
    ASSERT_TRUE(afterDelete);
    EXPECT_EQ(clipsIn(*afterDelete, 1), 0u);
    EXPECT_EQ(clipsIn(*afterDelete, 0), 1u);

    rig.stack.undo();
    auto afterUndo = rig.ws->publishedSnapshot();
    ASSERT_TRUE(afterUndo);
    EXPECT_EQ(clipsIn(*afterUndo, 1), 1u);
}

TEST(WorkspaceWiring, TheIdleCheckPublishesAChangeThatDidNotSignal)
{
    Rig rig;
    auto publishedDuration = [&rig] {
        auto snap = rig.ws->publishedSnapshot();
        if (!snap || !snap->timeline) return int64_t{-1};
        const rt::Track* track = snap->timeline->track(rig.v1Index());
        return track && track->clipCount() ? track->clip(0)->duration() : int64_t{-1};
    };
    ASSERT_EQ(publishedDuration(), 48000);

    rig.clip->setDuration(24000);   // a plain setter: nothing marks it dirty
    EXPECT_EQ(publishedDuration(), 48000);

    // The verify timer runs once a second while paused.
    QElapsedTimer waited;
    waited.start();
    while (publishedDuration() != 24000 && waited.elapsed() < 3000)
        QApplication::processEvents(QEventLoop::AllEvents, 50);
    EXPECT_EQ(publishedDuration(), 24000);
}

TEST(WorkspaceWiring, DraggedSequenceTabsStillSwitchToTheirOwnSequence)
{
    Rig rig;
    rig.ws->openSequenceTab(1);
    rig.ws->refreshSequenceTabs();
    QTabBar* tabs = rig.sequenceTabs();
    ASSERT_EQ(tabs->count(), 2);

    // The user drags "Sequence 02" in front of "Sequence 01".
    tabs->moveTab(1, 0);
    ASSERT_EQ(tabs->tabText(0), QStringLiteral("Sequence 02"));

    std::vector<size_t> changed;
    QObject::connect(rig.ws.get(), &rt::TimelineWorkspace::sequenceTabChanged,
                     [&](size_t index) { changed.push_back(index); });
    tabs->setCurrentIndex(0);
    EXPECT_EQ(changed, (std::vector<size_t>{1}));

    // A later refresh (e.g. a rename) keeps the user's order.
    rig.seq1->setName("Renamed");
    rig.ws->refreshSequenceTabs();
    EXPECT_EQ(tabs->tabText(0), QStringLiteral("Renamed"));
    EXPECT_EQ(tabs->tabText(1), QStringLiteral("Sequence 01"));
}

namespace {

struct GroupView
{
    std::vector<std::string> visual;   // "<type>:<shotName>" per visual member
    std::vector<uint64_t> visualIds;
    std::vector<std::string> other;    // shot names of non-visual members
};

GroupView groupMembers(const rt::Timeline& timeline, uint64_t groupId)
{
    GroupView view;
    for (size_t ti = 0; ti < timeline.trackCount(); ++ti) {
        const rt::Track* track = timeline.track(ti);
        for (size_t ci = 0; ci < track->clipCount(); ++ci) {
            const rt::Clip* c = track->clip(ci);
            if (c->groupId() != groupId) continue;
            if (c->isVisual()) {
                view.visual.push_back(std::to_string(static_cast<int>(c->clipType())) +
                                      ":" + c->shotName());
                view.visualIds.push_back(c->id());
            } else {
                view.other.push_back(c->shotName());
            }
        }
    }
    return view;
}

} // namespace

TEST(WorkspaceWiring, ShotSwitchReplacesTheGroupAndUndoRestoresIt)
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("rt_ws_shot_switch_" + std::to_string(QCoreApplication::applicationPid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    rt::ShotPresetManager presets;
    presets.scan(dir);
    ASSERT_TRUE(presets.save(rt::ShotPreset::createDefault("Rapi")));

    Rig rig;
    rig.ws->setShotPresetManager(&presets);
    rig.clip->setGroupId(7);
    rig.clip->setShotName("Old Shot");
    rt::Track* a1 = rig.seq0->addAudioTrack("A1");
    auto audio = std::make_unique<rt::AudioClip>();
    audio->setDuration(48000);
    audio->setGroupId(7);
    audio->setShotName("Old Shot");
    a1->addClip(std::move(audio));
    const uint64_t oldId = rig.clip->id();
    const GroupView before = groupMembers(*rig.seq0, 7);

    emit rig.ws->propertiesPanel()->shotSwitchRequested(7, "Rapi - Default");
    QApplication::processEvents();

    const GroupView after = groupMembers(*rig.seq0, 7);
    ASSERT_EQ(after.visual.size(), 1u);
    EXPECT_EQ(after.visual.front(),
              std::to_string(static_cast<int>(rt::ClipType::Spine)) + ":Rapi - Default");
    EXPECT_NE(after.visualIds.front(), oldId);
    EXPECT_EQ(after.other, (std::vector<std::string>{"Rapi - Default"}));
    // The Properties panel follows the new shot's first visual clip.
    ASSERT_NE(rig.ws->propertiesPanel()->clip(), nullptr);
    EXPECT_EQ(rig.ws->propertiesPanel()->clip()->id(), after.visualIds.front());
    EXPECT_EQ(rig.ws->selection().clip, rig.ws->propertiesPanel()->clip());

    ASSERT_TRUE(rig.stack.undo());
    const GroupView undone = groupMembers(*rig.seq0, 7);
    EXPECT_EQ(undone.visual, before.visual);
    EXPECT_EQ(undone.visualIds, (std::vector<uint64_t>{oldId}));
    EXPECT_EQ(undone.other, (std::vector<std::string>{"Old Shot"}));

    ASSERT_TRUE(rig.stack.redo());
    const GroupView redone = groupMembers(*rig.seq0, 7);
    EXPECT_EQ(redone.visual, after.visual);
    EXPECT_EQ(redone.visualIds, after.visualIds);

    rig.ws.reset();
    fs::remove_all(dir);
}

namespace {

// One token per track, top to bottom: "<V|A><clip types and layer ids>".
std::string trackLayout(const rt::Timeline& timeline)
{
    std::string out;
    for (size_t ti = 0; ti < timeline.trackCount(); ++ti) {
        const rt::Track* track = timeline.track(ti);
        if (!out.empty()) out += " | ";
        out += track->type() == rt::TrackType::Video ? "V[" : "A[";
        for (size_t ci = 0; ci < track->clipCount(); ++ci) {
            const rt::Clip* c = track->clip(ci);
            if (ci) out += ",";
            out += std::to_string(static_cast<int>(c->clipType())) + ":" + c->layerId();
        }
        out += "]";
    }
    return out;
}

} // namespace

TEST(WorkspaceWiring, ShotSwitchToABiggerShotAddsTracksAndUndoRemovesThem)
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("rt_ws_shot_switch_big_" + std::to_string(QCoreApplication::applicationPid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    rt::ShotPresetManager presets;
    presets.scan(dir);
    rt::ShotPreset big("Big");
    rt::BackgroundState bg;
    bg.path = "C:/missing/stage.png";
    bg.posX = 0.25f;
    big.addBackground(bg);
    rt::CharacterState a;
    a.characterName = "Rapi";
    a.animation = "idle";
    a.flipX = true;
    big.addCharacter(a);
    rt::CharacterState b;
    b.characterName = "Anis";
    big.addCharacter(b);
    rt::CharacterState hidden;
    hidden.characterName = "Hidden";
    hidden.visible = false;
    big.addCharacter(hidden);
    ASSERT_TRUE(presets.save(big));

    Rig rig;
    rig.ws->setShotPresetManager(&presets);
    rig.clip->setGroupId(9);
    // A clip on another track overlapping the group keeps that track busy.
    rt::Track* v2 = rig.seq0->addVideoTrack("V2");
    auto busy = std::make_unique<rt::VideoClip>();
    busy->setDuration(48000);
    busy->setLayerId("busy");
    v2->addClip(std::move(busy));
    const std::string before = trackLayout(*rig.seq0);

    emit rig.ws->propertiesPanel()->shotSwitchRequested(9, "Big");
    QApplication::processEvents();
    const std::string after = trackLayout(*rig.seq0);
    // The preset lists the background first, so it is the FRONT layer.
    EXPECT_EQ(after, "V[1:background_0] | V[0:char_0] | V[0:char_1] | V[1:busy] | V[] | A[]");
    std::vector<std::string> labels;
    for (size_t ti = 0; ti < rig.seq0->trackCount(); ++ti)
        for (size_t ci = 0; ci < rig.seq0->track(ti)->clipCount(); ++ci) {
            rt::Clip* c = rig.seq0->track(ti)->clip(ci);
            if (c->groupId() == 9)
                labels.push_back(c->label() + "@" + std::to_string(c->timelineIn()) + "+" +
                                 std::to_string(c->duration()) + " x" +
                                 std::to_string(c->positionX().defaultValue()) + " s" +
                                 std::to_string(c->scaleX().defaultValue()));
        }
    std::string joined;
    for (const auto& l : labels) joined += l + ";";
    EXPECT_EQ(joined,
              "stage@0+48000 x-480.000000 s1.000000;"
              "Rapi - idle@0+48000 x0.000000 s-1.000000;"
              "Anis - idle@0+48000 x0.000000 s1.000000;");

    ASSERT_TRUE(rig.stack.undo());
    EXPECT_EQ(trackLayout(*rig.seq0), before);
    ASSERT_TRUE(rig.stack.redo());
    EXPECT_EQ(trackLayout(*rig.seq0), after);

    rig.ws.reset();
    fs::remove_all(dir);
}

TEST(WorkspaceWiring, ShotSwitchUndoAffectsItsOwnSequenceAfterSwitchingSequences)
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("rt_ws_shot_switch_seq_" + std::to_string(QCoreApplication::applicationPid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    rt::ShotPresetManager presets;
    presets.scan(dir);
    ASSERT_TRUE(presets.save(rt::ShotPreset::createDefault("Rapi")));

    Rig rig;
    rig.ws->setShotPresetManager(&presets);
    rig.clip->setGroupId(7);
    const uint64_t oldId = rig.clip->id();
    const std::string seq0Before = trackLayout(*rig.seq0);

    emit rig.ws->propertiesPanel()->shotSwitchRequested(7, "Rapi - Default");
    QApplication::processEvents();
    const std::string seq0After = trackLayout(*rig.seq0);
    ASSERT_NE(seq0After, seq0Before);

    // The user opens the other sequence, then undoes.
    rig.project.setActiveSequence(1);
    rig.ws->setTimeline(rig.seq1);
    const std::string seq1Before = trackLayout(*rig.seq1);

    ASSERT_TRUE(rig.stack.undo());
    EXPECT_EQ(trackLayout(*rig.seq1), seq1Before);
    EXPECT_EQ(trackLayout(*rig.seq0), seq0Before);
    EXPECT_EQ(groupMembers(*rig.seq0, 7).visualIds, (std::vector<uint64_t>{oldId}));
    // The open sequence's panels are not pointed at the other sequence's clip.
    const rt::Clip* bound = rig.ws->propertiesPanel()->clip();
    EXPECT_TRUE(bound == nullptr || bound->id() != oldId);

    ASSERT_TRUE(rig.stack.redo());
    EXPECT_EQ(trackLayout(*rig.seq1), seq1Before);
    EXPECT_EQ(trackLayout(*rig.seq0), seq0After);

    rig.ws.reset();
    fs::remove_all(dir);
}

// ── Source Monitor clip markers ─────────────────────────────────────────────

TEST(WorkspaceWiring, SourceClipMarkersAreUndoableAndBelongToTheFile)
{
    ensureApp();
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "rt_workspace_clip_markers.mp4";
    if (!rt_test::writeIndexedVideo(path.string()))
        GTEST_SKIP() << "no MPEG-4 encoder in this FFmpeg";
    // The pool outlives the workspace: the Source Monitor holds it.
    auto cache = std::make_shared<rt::FrameCache>(64ull * 1024 * 1024);
    rt::MediaPool pool(cache);
    const uint64_t handle = pool.open(path.string());
    ASSERT_NE(handle, 0u);

    Rig rig;
    rt::SourceMonitor* source = rig.ws->sourceMonitor();
    ASSERT_NE(source, nullptr);
    QDockWidget* dock = rig.ws->dockForPanel(QStringLiteral("Source Monitor"));
    ASSERT_NE(dock, nullptr);

    source->loadClip(handle, &pool);
    EXPECT_EQ(dock->windowTitle(), QStringLiteral("Source: rt_workspace_clip_markers.mp4"));
    ASSERT_FALSE(source->mediaPath().empty());

    source->requestAddMarker();
    EXPECT_EQ(rig.project.sourceMarkersFor(source->mediaPath()).size(), 1u);
    EXPECT_EQ(source->clipMarkers().size(), 1u);
    EXPECT_EQ(rig.stack.undoCount(), 1u);

    source->requestAddMarker();   // one there already: no second marker, no step
    EXPECT_EQ(rig.stack.undoCount(), 1u);

    ASSERT_TRUE(rig.stack.undo());
    EXPECT_TRUE(rig.project.sourceMarkersFor(source->mediaPath()).empty());
    EXPECT_TRUE(source->clipMarkers().empty());
    ASSERT_TRUE(rig.stack.redo());
    EXPECT_EQ(source->clipMarkers().size(), 1u);

    // Clearing the monitor hides them; loading the file again shows them.
    source->clearClip();
    EXPECT_TRUE(source->clipMarkers().empty());
    EXPECT_EQ(dock->windowTitle(), QStringLiteral("Source Monitor"));
    source->loadClip(handle, &pool);
    EXPECT_EQ(source->clipMarkers().size(), 1u);

    source->clearClip();
    rig.ws.reset();
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST(WorkspaceWiring, StillIsDrawnAsideAfterPlaybackAndBeforeTheSequenceGoes)
{
    ensureApp();
    std::promise<void> gate;
    const auto opened = gate.get_future().share();
    std::atomic<bool> playing{false};
    std::atomic<int> used{0};
    std::vector<int64_t> drawn;   // one at a time: read once `used` has counted it
    rt::StillRenderer stills({
        [&](const rt::RenderRequest& request) {
            opened.wait();
            drawn.push_back(request.timelineTick);
            return std::make_shared<rt::CachedFrame>();
        },
        [&] { return playing.load(); }});
    const auto ask = [&](int64_t tick) {
        rt::RenderRequest request;
        request.timelineTick = tick;
        stills.request(request, [&](const std::shared_ptr<rt::CachedFrame>& frame) { if (frame) ++used; });
    };
    // The compositor is busy: nobody waits, and only the newest request stays.
    ask(1); ask(2); ask(3);
    EXPECT_EQ(used, 0);
    gate.set_value();
    ASSERT_TRUE(QTest::qWaitFor([&] { return used == 2; }, 5000));
    EXPECT_EQ(drawn, (std::vector<int64_t>{1, 3}));

    playing = true;
    ask(4);
    QTest::qWait(50);
    EXPECT_EQ(used, 2) << "Drew during playback";
    playing = false;
    stills.playbackStopped();
    ASSERT_TRUE(QTest::qWaitFor([&] { return used == 3; }, 5000));

    playing = true;
    ask(5);
    stills.finish();
    EXPECT_EQ(drawn, (std::vector<int64_t>{1, 3, 4, 5}));
}

#ifdef ROUNDTABLE_HAS_SPINE
namespace {
// A real Spine engine without external character files or a GPU requirement.
std::shared_ptr<rt::CompositeService::SpineSharedData> lifetimeTestSkeleton()
{
    auto shared = std::make_shared<rt::CompositeService::SpineSharedData>();
    shared->loadState = rt::ResourceLoadState::Ready;
    shared->boundsCached = true;
    shared->skelBytes.push_back(0); // parsed data below is the loading authority
    shared->parsed = std::make_shared<rt::SpineParsedSkeleton>();
    shared->parsed->skelData.reset(new spine::SkeletonData());
    shared->parsed->skelData->getBones().add(
        new spine::BoneData(0, spine::String("root")));
    return shared;
}
}

TEST(WorkspaceWiring, OverwriteUndoKeepsInflightSpineSnapshotAlive)
{
    ensureApp();
    rt::Timeline timeline;
    auto* track = timeline.addVideoTrack("V1");
    rt::CommandStack stack;
    auto original = std::make_unique<rt::SpineClip>("Lifetime fixture", "default");
    original->setDuration(480000);
    const auto originalId = original->id();
    track->addClip(std::move(original));
    auto incoming = std::make_unique<rt::SpineClip>("Lifetime fixture", "default");
    incoming->setTimelineIn(192000);
    incoming->setDuration(96000);
    const auto incomingId = incoming->id();
    track->addClip(std::move(incoming));
    auto overwrite = rt::EditOperations::resolveOverlaps(timeline, 0, incomingId);
    ASSERT_NE(overwrite, nullptr);
    stack.execute(std::move(overwrite));
    rt::SpineClip* remnant = nullptr;
    for (size_t i = 0; i < track->clipCount(); ++i) {
        auto* clip = track->clip(i);
        if (clip->id() != originalId && clip->id() != incomingId)
            remnant = dynamic_cast<rt::SpineClip*>(clip);
    }
    ASSERT_NE(remnant, nullptr);
    auto snapshotClip = remnant->clone();
    snapshotClip->setId(remnant->id());

    rt::TimelineWorkspace workspace;
    auto* service = workspace.compositeService();
    service->storeSpineSharedData(service->spineCharKey(*remnant), lifetimeTestSkeleton());
    workspace.setCommandStack(&stack);
    workspace.setTimeline(&timeline);
    auto* state = service->getOrCreateSpineState(remnant);
    ASSERT_NE(state, nullptr);
    ASSERT_TRUE(state->engine.isLoaded());
    state->cachedFrame = std::make_shared<rt::CachedFrame>();
    std::weak_ptr<rt::CachedFrame> lifetime = state->cachedFrame;
    std::promise<void> started;
    auto ready = started.get_future();
    auto frame = std::async(std::launch::async, [&] {
        std::lock_guard lock(service->compositeMutex());
        started.set_value();
        // Let the UI run the actual undo-refresh path while this older
        // snapshot owns an in-flight render transaction.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const bool alive = !lifetime.expired();
        // Avoid undefined behavior even when this test catches a regression.
        if (alive) {
            state->engine.evaluateAtTime(0.25f, 0.25f);
            (void)state->engine.extractMeshes();
        }
        return alive;
    });
    ready.wait();
    EXPECT_TRUE(stack.undo());
    workspace.refreshAfterUndoRedo();
    EXPECT_TRUE(frame.get()) << "Undo freed a Spine engine still owned by an in-flight frame";
    EXPECT_TRUE(lifetime.expired()) << "The removed remnant is reclaimed after rendering";
    EXPECT_EQ(service->spineCache().count(snapshotClip->id()), 0u);
}

TEST(WorkspaceWiring, PropertyEvictionWaitsUntilSpineFrameFinishes)
{
    rt::CompositeService service;
    rt::SpineClip clip("Lifetime fixture", "default");
    service.storeSpineSharedData(service.spineCharKey(clip), lifetimeTestSkeleton());
    auto* state = service.getOrCreateSpineState(&clip);
    ASSERT_NE(state, nullptr);
    state->cachedFrame = std::make_shared<rt::CachedFrame>();
    std::weak_ptr<rt::CachedFrame> lifetime = state->cachedFrame;
    std::unique_lock renderLock(service.compositeMutex());
    std::promise<void> started;
    auto ready = started.get_future();
    auto edit = std::async(std::launch::async, [&] {
        started.set_value();
        service.evictSpineState(clip.id());
    });
    ready.wait();
    const bool waiting = edit.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;
    const bool alive = !lifetime.expired();
    renderLock.unlock();
    edit.get();
    EXPECT_TRUE(waiting);
    EXPECT_TRUE(alive) << "A property edit destroyed the active frame's engine";
    EXPECT_TRUE(lifetime.expired());
}

TEST(WorkspaceWiring, UndoResyncWaitsUntilSpineFrameFinishes)
{
    rt::CompositeService service;
    rt::SpineClip clip("Lifetime fixture", "default");
    service.storeSpineSharedData(service.spineCharKey(clip), lifetimeTestSkeleton());
    auto* state = service.getOrCreateSpineState(&clip);
    ASSERT_NE(state, nullptr);
    clip.setAnimationSpeed(2.0f);
    std::unique_lock renderLock(service.compositeMutex());
    std::promise<void> started;
    auto ready = started.get_future();
    auto edit = std::async(std::launch::async, [&] {
        started.set_value();
        service.resyncSpineClip(&clip);
    });
    ready.wait();
    const bool waiting = edit.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;
    renderLock.unlock();
    edit.get();
    EXPECT_TRUE(waiting) << "Undo mutated the active frame's animation state";
    EXPECT_FLOAT_EQ(state->appliedSpeed, 2.0f);
}
#endif
