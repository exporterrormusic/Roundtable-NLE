/*
 * test_main_window.cpp — Unit tests for Step 26: Main Window & Workspace
 *
 * Tests:
 *   - Theme colors and palette
 *   - App initialization lifecycle
 *   - MainWindow construction and panel creation
 *   - Menu bar structure
 *   - Toolbar structure
 *   - Dock widget management
 *   - Workspace save/restore
 *   - Full-screen toggle
 */

#include <gtest/gtest.h>

#include "App.h"
#include "MainWindow.h"
#include "ProjectController.h"
#include "LibraryFiles.h"
#include <QInputDialog>
#include "Settings.h"
#include "Theme.h"
#include "WorkspaceTheme.h"
#include <QToolButton>
#include "ShortcutManager.h"

#include "command/CommandStack.h"
#include "command/LambdaCommand.h"
#include "panels/audio/AudioSync.h"
#include "workspace/sourceSidebar.h"
#include "project/ProjectSaveState.h"
#include "project/BinaryIO.h"
#include "project/AutoSave.h"
#include "audio/AudioEngine.h"
#include "playback/PlaybackController.h"
#include "widgets/MediaDragTreeWidget.h"
#include "project/Project.h"
#include "project/ProjectSerializer.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/VideoClip.h"
#include "timeline/AudioClip.h"
#include "timeline/GraphicClip.h"
#include "timeline/GraphicLayer.h"
#include "widgets/TimelineTrackWidget.h"

// Panels (for type checking)
#include "panels/characters/CharacterBrowser.h"
#include "panels/effects/EffectControlsPanel.h"
#include "panels/effects/EffectsPanel.h"
#include "panels/effects/GraphicsEditorPanel.h"
#include "panels/export/ExportPanel.h"
#include "../support/KeepSetting.h"
#include "panels/export/ExportRenderExecutor.h"
#include "panels/export/ExportRenderSession.h"
#include "panels/project/ProjectPanel.h"
#include "panels/properties/PropertiesPanel.h"
#include "panels/project/ProjectBin.h"
#include "panels/monitors/SourceMonitor.h"
#include "panels/monitors/ProgramMonitor.h"
#include "viewport/Viewport.h"
#include "widgets/MiniTimeline.h"
#include "widgets/NavRail.h"
#include "UiScale.h"
#include "widgets/VUMeter.h"
#include "AudioMixdown.h"
#include <QTreeWidgetItemIterator>
#include "panels/timeline/DockBehavior.h"
#include "panels/timeline/TimelinePanel.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "cache/FrameCache.h"
#include "playback/MediaPool.h"
#include "ai/ScriptMatcher.h"
#include "Constants.h"
#include <QDoubleSpinBox>
#include <iostream>
#include "CompositeService.h"
#include "GpuContext.h"
#include "GpuWorkSubmission.h"
#include "RenderGpuResources.h"
#include "SpineRenderer.h"

#include <QApplication>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QFile>
#include <QFileInfo>
#include <QDialog>
#include <QListWidget>
#include <QStatusBar>
#include <QMenu>
#include <QComboBox>
#include <QDir>
#include <QDockWidget>
#include <QEventLoop>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenuBar>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QSettings>
#include <QTemporaryDir>
#include <QSplitter>
#include <QTabBar>
#include <QTest>
#include <QThread>
#include <QTimer>
#include <QElapsedTimer>
#include <QMimeData>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QUrl>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// ═════════════════════════════════════════════════════════════════════════════
// QApplication fixture
// ═════════════════════════════════════════════════════════════════════════════

namespace {

int    g_argc = 1;
char   g_arg0[] = "test_main_window";
char*  g_argv[] = {g_arg0, nullptr};

class MainWindowTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        static QTemporaryDir settings;
        ASSERT_TRUE(settings.isValid());
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());
        if (!QApplication::instance()) {
            m_app = std::make_unique<QApplication>(g_argc, g_argv);
        }
        ASSERT_TRUE(projects.isValid());
        rt::appSettings().clear(); // This fixture always uses a disposable INI directory.
        rt::appSettings().setValue("ProjectsDirectory", projects.path());
        // Headless UI tests must never block on the first-use personal-model
        // acknowledgement dialog.
        QSettings().setValue(
            QStringLiteral("transcription/crisperWhisperPersonalAccepted"), true);
    }

    QTemporaryDir projects;
    std::unique_ptr<QApplication> m_app;
};

} // anonymous namespace

using namespace rt;

// ═════════════════════════════════════════════════════════════════════════════
// Theme tests
// ═════════════════════════════════════════════════════════════════════════════

TEST(ThemeTest, ColorsNotNull)
{
    const auto& c = Theme::colors();
    EXPECT_TRUE(c.window.isValid());
    EXPECT_TRUE(c.text.isValid());
    EXPECT_TRUE(c.base.isValid());
    EXPECT_TRUE(c.highlight.isValid());
}

TEST(ThemeTest, WindowIsDark)
{
    const auto& c = Theme::colors();
    // Dark theme window should have low luminance
    EXPECT_LT(c.window.red(), 60);
    EXPECT_LT(c.window.green(), 60);
    EXPECT_LT(c.window.blue(), 60);
}

TEST(ThemeTest, TextIsBright)
{
    const auto& c = Theme::colors();
    EXPECT_GT(c.text.red(), 150);
    EXPECT_GT(c.text.green(), 150);
    EXPECT_GT(c.text.blue(), 150);
}

TEST(ThemeTest, PaletteValid)
{
    QPalette p = Theme::palette();
    EXPECT_EQ(p.color(QPalette::Window), Theme::colors().window);
    EXPECT_EQ(p.color(QPalette::Text), Theme::colors().text);
    EXPECT_EQ(p.color(QPalette::Highlight), Theme::colors().highlight);
}

TEST(ThemeTest, StylesheetNotEmpty)
{
    QString ss = Theme::stylesheet();
    EXPECT_FALSE(ss.isEmpty());
    EXPECT_TRUE(ss.contains("QDockWidget"));
    EXPECT_TRUE(ss.contains("QMenuBar"));
    EXPECT_TRUE(ss.contains("QScrollBar"));
    EXPECT_TRUE(ss.contains("QToolButton"));
    EXPECT_TRUE(ss.contains("QStatusBar"));
    EXPECT_TRUE(ss.contains("QTabBar"));
}

TEST(ThemeTest, TimelineColors)
{
    const auto& c = Theme::colors();
    // Playhead should be blueish (Premiere-style)
    EXPECT_GT(c.playhead.blue(), 200);
    // Clip colors should be distinguishable
    EXPECT_NE(c.clipVideo, c.clipAudio);
    EXPECT_NE(c.clipAudio, c.clipTitle);
    EXPECT_NE(c.clipTitle, c.clipSpine);
}

TEST(ThemeTest, DisabledPaletteIsDimmer)
{
    QPalette p = Theme::palette();
    QColor normalText = p.color(QPalette::Active, QPalette::Text);
    QColor disabledText = p.color(QPalette::Disabled, QPalette::Text);
    // Disabled text should be dimmer (lower value)
    EXPECT_LT(disabledText.lightness(), normalText.lightness());
}

TEST(ThemeTest, AccentColorExists)
{
    const auto& c = Theme::colors();
    EXPECT_TRUE(c.accent.isValid());
    // Accent should be blueish
    EXPECT_GT(c.accent.blue(), c.accent.red());
}

TEST_F(MainWindowTest, DockPanelChromeTracksOneActivePanel)
{
    qApp->setStyleSheet(Theme::stylesheet());

    QMainWindow host;
    host.setDocumentMode(true); // Matches the production MainWindow setting.

    QWidget nestedTabsHost(&host);
    auto* unrelatedTabs = new QTabBar(&nestedTabsHost);
    unrelatedTabs->setDocumentMode(true);
    unrelatedTabs->addTab(QStringLiteral("Unrelated"));

    auto* firstDock = new QDockWidget(QStringLiteral("First"), &host);
    auto* firstEditor = new QLineEdit(firstDock);
    firstDock->setWidget(firstEditor);
    host.addDockWidget(Qt::LeftDockWidgetArea, firstDock);

    auto* secondDock = new QDockWidget(QStringLiteral("Second"), &host);
    auto* secondEditor = new QLineEdit(secondDock);
    secondDock->setWidget(secondEditor);
    host.addDockWidget(Qt::LeftDockWidgetArea, secondDock);
    host.tabifyDockWidget(firstDock, secondDock);

    auto* thirdDock = new QDockWidget(QStringLiteral("Third"), &host);
    auto* thirdEditor = new QLineEdit(thirdDock);
    thirdDock->setWidget(thirdEditor);
    host.addDockWidget(Qt::RightDockWidgetArea, thirdDock);

    DockTabBarWatcher watcher(&host, &host);
    host.installEventFilter(&watcher);

    host.resize(720, 420);
    host.show();
    secondDock->raise();
    secondEditor->setFocus(Qt::OtherFocusReason);
    {
        QEventLoop loop;
        QTimer::singleShot(10, &loop, &QEventLoop::quit);
        loop.exec();
    }

    QTabBar* dockTabs = nullptr;
    for (auto* tabs : host.findChildren<QTabBar*>()) {
        if (tabs->property("roundtableDockTabBar").toBool()) {
            dockTabs = tabs;
            break;
        }
    }
    ASSERT_NE(dockTabs, nullptr);
    EXPECT_FALSE(unrelatedTabs->property("roundtableDockTabBar").toBool());
    EXPECT_EQ(dockTabs->height(), Theme::metrics().panelHeaderHeight);
    EXPECT_TRUE(secondDock->property("panelFocused").toBool());
    EXPECT_FALSE(firstDock->property("panelFocused").toBool());
    EXPECT_FALSE(thirdDock->property("panelFocused").toBool());
    EXPECT_TRUE(dockTabs->property("panelBarActive").toBool());

    thirdEditor->setFocus(Qt::OtherFocusReason);
    {
        QEventLoop loop;
        QTimer::singleShot(10, &loop, &QEventLoop::quit);
        loop.exec();
    }

    EXPECT_TRUE(thirdDock->property("panelFocused").toBool());
    EXPECT_FALSE(firstDock->property("panelFocused").toBool());
    EXPECT_FALSE(secondDock->property("panelFocused").toBool());
    EXPECT_FALSE(dockTabs->property("panelBarActive").toBool());
}

TEST_F(MainWindowTest, ProductionTimelineUsesOneActiveDockTabGroup)
{
    qApp->setStyleSheet(Theme::stylesheet());

    TimelineWorkspace workspace;
    workspace.buildPanels();

    // Saved layouts can move Captions out of the right-side group and tab it
    // with Source Monitor after the watcher has already been constructed.
    auto* sourceDock = workspace.dockForPanel(QStringLiteral("Source Monitor"));
    auto* captionsDock = workspace.dockForPanel(QStringLiteral("Captions"));
    ASSERT_NE(sourceDock, nullptr);
    ASSERT_NE(captionsDock, nullptr);
    auto* dockHost = qobject_cast<QMainWindow*>(sourceDock->parentWidget());
    ASSERT_NE(dockHost, nullptr);
    dockHost->tabifyDockWidget(sourceDock, captionsDock);

    workspace.resize(1600, 900);
    workspace.show();
    // The active group follows keyboard focus, which only arrives once this
    // window is active -- with parallel test processes (ctest -j) another
    // window can hold activation for a while, so wait for it instead of a
    // fixed 20 ms.
    workspace.activateWindow();
    (void)QTest::qWaitForWindowActive(&workspace, 3000);

    sourceDock->raise();
    sourceDock->setFocusPolicy(Qt::StrongFocus);
    sourceDock->setFocus(Qt::OtherFocusReason);
    auto sourceGroupActive = [&]() {
        for (auto* tabs : workspace.findChildren<QTabBar*>()) {
            if (!tabs->property("roundtableDockTabBar").toBool()) continue;
            for (int index = 0; index < tabs->count(); ++index)
                if (tabs->tabText(index) == QStringLiteral("Source Monitor"))
                    return tabs->property("panelBarActive").toBool();
        }
        return false;
    };
    QElapsedTimer waited;
    waited.start();
    do {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    } while (!sourceGroupActive() && waited.elapsed() < 2000);

    QTabBar* sourceTabs = nullptr;
    int activeGroups = 0;
    int dockTabBars = 0;
    for (auto* tabs : workspace.findChildren<QTabBar*>()) {
        if (!tabs->property("roundtableDockTabBar").toBool()) continue;
        ++dockTabBars;
        if (tabs->property("panelBarActive").toBool()) ++activeGroups;
        for (int index = 0; index < tabs->count(); ++index) {
            if (tabs->tabText(index) == QStringLiteral("Source Monitor"))
                sourceTabs = tabs;
        }
    }

    EXPECT_GE(dockTabBars, 2);
    ASSERT_NE(sourceTabs, nullptr);
    EXPECT_EQ(sourceTabs->height(), Theme::metrics().panelHeaderHeight);
    EXPECT_TRUE(sourceTabs->property("panelBarActive").toBool());
    EXPECT_EQ(activeGroups, 1);
}

// ═════════════════════════════════════════════════════════════════════════════
// App lifecycle
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(MainWindowTest, AppInitBasic)
{
    App app;
    EXPECT_FALSE(app.isInitialized());
    EXPECT_TRUE(app.init());
    EXPECT_TRUE(app.isInitialized());
}

TEST_F(MainWindowTest, AppSubsystemsCreated)
{
    App app;
    app.init();
    EXPECT_NE(app.timeline(), nullptr);
    EXPECT_NE(app.commandStack(), nullptr);
    EXPECT_NE(app.shortcutManager(), nullptr);
    EXPECT_NE(app.audioEngine(), nullptr);
}

TEST_F(MainWindowTest, AppInstance)
{
    App app;
    EXPECT_EQ(App::instance(), &app);
}

TEST_F(MainWindowTest, AppDoubleInit)
{
    App app;
    EXPECT_TRUE(app.init());
    EXPECT_TRUE(app.init()); // Idempotent
}

TEST_F(MainWindowTest, IsolatedRenderResourcesDoNotAliasLiveGpuHelpers)
{
    App app;
    ASSERT_TRUE(app.init());

    auto& gpu = GpuContext::get();
    ASSERT_TRUE(gpu.isInitialized());

    RenderGpuResources isolated;
    ASSERT_TRUE(isolated.init());
    EXPECT_NE(isolated.graphicsCommandPool().handle(),
              gpu.graphicsCmdPool().handle());

    auto sharedCompositor = gpu.compositor(64, 36);
    auto isolatedCompositor = isolated.compositor(64, 36);
    ASSERT_NE(sharedCompositor, nullptr);
    ASSERT_NE(isolatedCompositor, nullptr);
    EXPECT_NE(static_cast<void*>(sharedCompositor.get()),
              static_cast<void*>(isolatedCompositor.get()));

    auto sharedEffects = gpu.effectProcessor(64, 36);
    auto isolatedEffects = isolated.effectProcessor(64, 36);
    ASSERT_NE(sharedEffects, nullptr);
    ASSERT_NE(isolatedEffects, nullptr);
    EXPECT_NE(sharedEffects, isolatedEffects);

    // A resolution change must select a new helper generation instead of
    // resizing the old generation in place. The old pointers remain valid for
    // submissions and presented frames that still reference their resources.
    const uint64_t waitsBeforeGenerationSwitch =
        gpu.scheduler().deviceWaitIdleCalls();
    auto sharedCompositor2 = gpu.compositor(96, 54);
    auto isolatedCompositor2 = isolated.compositor(96, 54);
    ASSERT_NE(sharedCompositor2, nullptr);
    ASSERT_NE(isolatedCompositor2, nullptr);
    EXPECT_NE(sharedCompositor2, sharedCompositor);
    EXPECT_NE(isolatedCompositor2, isolatedCompositor);
    EXPECT_EQ(gpu.compositor(64, 36), sharedCompositor);
    EXPECT_EQ(isolated.compositor(64, 36), isolatedCompositor);

    auto sharedTransition = gpu.transitionRenderer(64, 36);
    auto sharedTransition2 = gpu.transitionRenderer(96, 54);
    auto isolatedTransition = isolated.transitionRenderer(64, 36);
    auto isolatedTransition2 = isolated.transitionRenderer(96, 54);
    ASSERT_NE(sharedTransition, nullptr);
    ASSERT_NE(sharedTransition2, nullptr);
    ASSERT_NE(isolatedTransition, nullptr);
    ASSERT_NE(isolatedTransition2, nullptr);
    EXPECT_NE(sharedTransition2, sharedTransition);
    EXPECT_NE(isolatedTransition2, isolatedTransition);
    EXPECT_EQ(gpu.transitionRenderer(64, 36), sharedTransition);
    EXPECT_EQ(isolated.transitionRenderer(64, 36), isolatedTransition);

    auto sharedSpine = gpu.spineRenderer(64, 36);
    auto sharedSpine2 = gpu.spineRenderer(96, 54);
    auto isolatedSpine = isolated.spineRenderer(64, 36);
    auto isolatedSpine2 = isolated.spineRenderer(96, 54);
    ASSERT_NE(sharedSpine, nullptr);
    ASSERT_NE(sharedSpine2, nullptr);
    ASSERT_NE(isolatedSpine, nullptr);
    ASSERT_NE(isolatedSpine2, nullptr);
    EXPECT_NE(sharedSpine2, sharedSpine);
    EXPECT_NE(isolatedSpine2, isolatedSpine);
    EXPECT_EQ(gpu.spineRenderer(64, 36), sharedSpine);
    EXPECT_EQ(isolated.spineRenderer(64, 36), isolatedSpine);

    // Simultaneously active characters at one resolution must own distinct
    // framebuffers and atlas sets. Re-requesting the same exact identity must
    // reuse its renderer so export does not churn atlases every frame.
    auto sharedSpineAlice = gpu.spineRenderer(64, 36, "Alice|Default|0");
    auto sharedSpineBob = gpu.spineRenderer(64, 36, "Bob|Default|0");
    auto isolatedSpineAlice =
        isolated.spineRenderer(64, 36, "Alice|Default|0");
    auto isolatedSpineBob =
        isolated.spineRenderer(64, 36, "Bob|Default|0");
    ASSERT_NE(sharedSpineAlice, nullptr);
    ASSERT_NE(sharedSpineBob, nullptr);
    ASSERT_NE(isolatedSpineAlice, nullptr);
    ASSERT_NE(isolatedSpineBob, nullptr);
    EXPECT_NE(sharedSpineAlice, sharedSpineBob);
    EXPECT_NE(isolatedSpineAlice, isolatedSpineBob);
    EXPECT_EQ(gpu.spineRenderer(64, 36, "Alice|Default|0"),
              sharedSpineAlice);
    EXPECT_EQ(isolated.spineRenderer(64, 36, "Bob|Default|0"),
              isolatedSpineBob);
    EXPECT_NE(sharedSpineAlice->outputDescriptorInfo().imageView,
              sharedSpineBob->outputDescriptorInfo().imageView);
    EXPECT_NE(isolatedSpineAlice->outputDescriptorInfo().imageView,
              isolatedSpineBob->outputDescriptorInfo().imageView);

    // Spine and the compositor share the graphics queue, so framebuffer
    // reuse is ordered by GPU submissions and must never drain a queue on
    // the calling thread. Two cycles also exercise completed command-buffer
    // reclamation before the second allocation.
    const uint64_t queueWaitsBeforeSpine =
        gpu.scheduler().queueWaitIdleCalls();
    for (int frame = 0; frame < 2; ++frame) {
        ASSERT_TRUE(sharedSpine->beginFrame());
        ASSERT_TRUE(sharedSpine->endFrame());
        ASSERT_TRUE(sharedSpine->waitForFrame());
    }
    ASSERT_TRUE(sharedSpineAlice->beginFrame());
    ASSERT_TRUE(sharedSpineAlice->endFrame());
    ASSERT_TRUE(sharedSpineAlice->waitForFrame());
    ASSERT_TRUE(sharedSpineBob->beginFrame());
    ASSERT_TRUE(sharedSpineBob->endFrame());
    ASSERT_TRUE(sharedSpineBob->waitForFrame());
    EXPECT_EQ(gpu.scheduler().queueWaitIdleCalls(),
              queueWaitsBeforeSpine);

    EXPECT_EQ(gpu.scheduler().deviceWaitIdleCalls(),
              waitsBeforeGenerationSwitch);

    std::weak_ptr<int> submissionLease;
    {
        GpuWorkSubmission ownedSubmission;
        ASSERT_TRUE(ownedSubmission.init(
            gpu.vkDevice(), isolated.graphicsCommandPool().handle()));
        ASSERT_TRUE(ownedSubmission.beginRecording());
        auto lease = std::make_shared<int>(42);
        submissionLease = lease;
        ownedSubmission.retainForCurrentSlot(lease);
        lease.reset();
        EXPECT_FALSE(submissionLease.expired());
        ASSERT_TRUE(ownedSubmission.endRecording());
        ASSERT_TRUE(ownedSubmission.submit(gpu.graphicsQueue()));
        EXPECT_TRUE(ownedSubmission.waitForAll(5'000'000'000ull));
        // waitForAll establishes safety but the slot releases at its explicit
        // reuse/destruction boundary, not from an unrelated waiter.
        EXPECT_FALSE(submissionLease.expired());
    }
    EXPECT_TRUE(submissionLease.expired());

    // Resource-bundle command pools are session-owned. Drop caller leases
    // before explicitly ending that session, matching production shutdown.
    isolatedSpine2.reset();
    isolatedSpine.reset();
    isolatedTransition2.reset();
    isolatedTransition.reset();
    isolatedEffects.reset();
    isolatedCompositor2.reset();
    isolatedCompositor.reset();

    const uint64_t waitsBeforeScopedShutdown =
        gpu.scheduler().deviceWaitIdleCalls();
    isolated.shutdown(GpuTeardownMode::SessionScoped);
    EXPECT_EQ(gpu.scheduler().deviceWaitIdleCalls(),
              waitsBeforeScopedShutdown);

    {
        CompositeService exportService(
            CompositeService::GpuResourceMode::Isolated);
        exportService.shutdown();
    }
    EXPECT_EQ(gpu.scheduler().deviceWaitIdleCalls(),
              waitsBeforeScopedShutdown);
}

TEST_F(MainWindowTest, AppCreateMainWindow)
{
    App app;
    app.init();
    EXPECT_TRUE(app.createMainWindow());
    EXPECT_NE(app.mainWindow(), nullptr);
}

TEST_F(MainWindowTest, AppMainWindowBeforeInit)
{
    App app;
    EXPECT_FALSE(app.createMainWindow()); // Should fail
}

// ═════════════════════════════════════════════════════════════════════════════
// MainWindow construction
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(MainWindowTest, FailedSaveDoesNotAuthorizeReplacement)
{
    MainWindow mw;
    auto& controller = mw.projectController();
    auto project = Project::createNew("Keep me");
    const QString blocker = projects.filePath("file-not-directory");
    QFile file(blocker);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.close();
    project->setFilePath((blocker + "/Keep me.rtp").toStdWString());
    project->setModified();
    mw.adoptCurrentProject(std::move(project));

    // Exercise the real unsaved-changes and error dialogs. Saving below a
    // regular file must fail even if the test has administrator privileges.
    int dialogs = 0;
    QTimer respond;
    QObject::connect(&respond, &QTimer::timeout, &mw, [&] {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!box) return;
        ++dialogs;
        if (auto* save = box->button(QMessageBox::Save))
            save->click();
        else
            box->accept();
    });
    respond.start(10);
    EXPECT_FALSE(controller.checkUnsavedChanges());
    EXPECT_EQ(dialogs, 2);
    EXPECT_TRUE(mw.currentProject()->isModified());
}

TEST_F(MainWindowTest, SaveCancelledOrDiskFullVetoesCloseOpenRecentAndNew)
{
    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    mw.buildMenuBar();
    auto& controller = mw.projectController();
    controller.setCurrentProject(Project::createNew("Unsaved"));
    auto* live = mw.currentProject();
    auto* timeline = mw.timeline();
    auto* sync = mw.audioSync();
    ASSERT_NE(sync, nullptr);
    ASSERT_TRUE(sync->loadScript("HOST: Keep this take.\n", "memory://unsaved"));
    const auto blob = sync->serializeToBlob();
    commands.execute(std::make_unique<LambdaCommand>("Edit", [] {}, [] {}));
    const QString title = mw.windowTitle();
    const QString other = projects.filePath("Other.rtp");
    controller.addToRecentFiles(other);
    ASSERT_NE(mw.recentProjectsMenu(), nullptr);
    ASSERT_FALSE(mw.recentProjectsMenu()->actions().empty());
    const auto recent = appSettings().value("RecentFiles");
    const QString file = projects.filePath("Draft.rtp");
    const QString finalPath = projects.filePath("Draft/Draft.rtp");

    for (bool cancel : {true, false}) {
        int choices = 0, writes = 0, errors = 0;
        ProjectController::SaveServices services;
        services.askUnsaved = [] { return QMessageBox::Save; };
        services.choosePath = [&] {
            ++choices;
            EXPECT_FALSE(controller.checkUnsavedChanges()); // Nested close during Save As.
            return cancel ? QString{} : file;
        };
        services.confirmDestination = [&](const QString& path, bool exists) {
            EXPECT_EQ(path, finalPath);
            EXPECT_FALSE(exists);
            return true;
        };
        services.write = [&](const Project& project, const std::filesystem::path&,
                             const ProjectSaveState& state, bool replace, std::string& error) {
            ++writes;
            EXPECT_FALSE(replace);
            EXPECT_EQ(project.name(), "Unsaved");
            EXPECT_TRUE(project.filePath().empty());
            EXPECT_EQ(state.name, "Draft");
            EXPECT_EQ(state.audioSyncBlob, blob);
            error = "Simulated disk full";
            return false;
        };
        services.reportFailure = [&](const QString& message) {
            ++errors;
            EXPECT_TRUE(message.contains("Simulated disk full"));
        };
        controller.setSaveServices(std::move(services));
        QCloseEvent close;
        QApplication::sendEvent(&mw, &close);
        EXPECT_FALSE(close.isAccepted());
        controller.onOpenProject();
        mw.recentProjectsMenu()->actions().first()->trigger();
        controller.onOpenProjectFromPanel("Other");
        controller.onCreateProjectFromPanel("Replacement", 1920, 1080, 30, projects.path());
        EXPECT_EQ(choices, 5);
        EXPECT_EQ(writes, cancel ? 0 : 5);
        EXPECT_EQ(errors, writes);
        ASSERT_EQ(mw.currentProject(), live);
        EXPECT_EQ(mw.timeline(), timeline);
        EXPECT_EQ(mw.windowTitle(), title);
        EXPECT_EQ(live->name(), "Unsaved");
        EXPECT_TRUE(live->filePath().empty());
        EXPECT_TRUE(live->isModified());
        EXPECT_TRUE(live->audioSyncBlob().empty());
        EXPECT_EQ(sync->serializeToBlob(), blob);
        EXPECT_TRUE(commands.canUndo());
        EXPECT_EQ(appSettings().value("RecentFiles"), recent);
        EXPECT_FALSE(appSettings().contains("workspace/project/Draft/version"));
        EXPECT_FALSE(QFileInfo::exists(finalPath));
        EXPECT_FALSE(QFileInfo::exists(projects.filePath("Replacement")));
    }
    // Only AudioSync is dirty. A failed save must not have advanced its baseline.
    live->setModified(false);
    ProjectController::SaveServices services;
    services.askUnsaved = [] { return QMessageBox::Cancel; };
    controller.setSaveServices(services);
    EXPECT_FALSE(controller.checkUnsavedChanges());
    services.askUnsaved = [] { return QMessageBox::Discard; };
    controller.setSaveServices(services);
    EXPECT_TRUE(controller.checkUnsavedChanges());
}

TEST_F(MainWindowTest, SaveAsConfirmsActualPathAndKeepsBinSelectionAndHistory)
{
    using Mode = ProjectController::SaveMode;
    using Status = ProjectController::SaveStatus;
    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    auto& controller = mw.projectController();
    const QString oldPath = projects.filePath("Old/Old.rtp");
    ASSERT_TRUE(QDir().mkpath(QFileInfo(oldPath).absolutePath()));
    auto old = Project::createNew("Old");
    old->setFilePath(oldPath.toStdWString());
    ASSERT_TRUE(ProjectSerializer{}.save(*old, old->filePath()));
    controller.setCurrentProject(std::move(old));
    auto* project = mw.currentProject();
    auto* timeline = mw.timeline();
    auto* bin = mw.projectBin();
    ASSERT_NE(bin, nullptr);
    bin->restoreBinModel({{64, "offline.wav", "Voice", 0xff336699}},
                         {{"Takes", false, {"offline.wav"}}});
    auto* tree = bin->findChild<MediaDragTreeWidget*>();
    ASSERT_NE(tree, nullptr);
    const auto folders = tree->findItems("Takes", Qt::MatchExactly);
    ASSERT_EQ(folders.size(), 1);
    tree->setCurrentItem(folders.first());
    folders.first()->setExpanded(false);
    commands.execute(std::make_unique<LambdaCommand>("Bin edit", [] {}, [] {}));
    const QString name = QStringLiteral("Ma\u00f1ana_\u6771\u4eac");
    const QString chosen = projects.filePath("Old/" + name);
    const QString actual = projects.filePath(name + "/" + name + ".rtp");
    ASSERT_TRUE(QDir().mkpath(QFileInfo(actual).absolutePath()));
    ASSERT_TRUE(QFile::copy(oldPath, actual));
    auto bytes = [](const QString& path) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return QByteArray{};
        return f.readAll();
    };
    const auto original = bytes(oldPath);
    ASSERT_FALSE(original.isEmpty());
    bool confirm = false;
    int prompts = 0;
    ProjectController::SaveServices services;
    services.choosePath = [&] { return chosen; };
    services.confirmDestination = [&](const QString& path, bool exists) {
        ++prompts;
        EXPECT_EQ(path, actual);
        EXPECT_TRUE(exists);
        return confirm;
    };
    services.askUnsaved = [] { return QMessageBox::Cancel; };
    controller.setSaveServices(services);
    auto result = controller.saveProject(Mode::SaveAs);
    EXPECT_EQ(result.status, Status::Cancelled);
    EXPECT_EQ(result.path, actual);
    EXPECT_EQ(bytes(actual), original);
    EXPECT_EQ(project->name(), "Old");
    EXPECT_EQ(project->filePath(), std::filesystem::path(oldPath.toStdWString()));
    EXPECT_TRUE(project->isModified());
    EXPECT_EQ(tree->currentItem(), folders.first());

    confirm = true;
    result = controller.saveProject(Mode::SaveAs);
    ASSERT_EQ(result.status, Status::Saved) << result.error.toStdString();
    EXPECT_EQ(prompts, 2);
    EXPECT_EQ(bytes(oldPath), original);
    EXPECT_EQ(bytes(actual + ".bak"), original);
    EXPECT_EQ(result.path, actual);
    ASSERT_EQ(mw.currentProject(), project);
    EXPECT_EQ(mw.timeline(), timeline);
    EXPECT_EQ(mw.timelineWorkspace()->project(), project);
    EXPECT_EQ(tree->currentItem(), folders.first());
    EXPECT_TRUE(mw.windowTitle().contains(name));
    EXPECT_EQ(project->name(), name.toStdString());
    EXPECT_EQ(project->filePath(), std::filesystem::path(actual.toStdWString()));
    EXPECT_FALSE(project->isModified());
    EXPECT_TRUE(controller.checkUnsavedChanges());
    EXPECT_EQ(appSettings().value("RecentFiles").toStringList().value(0), actual);
    EXPECT_TRUE(appSettings().contains("workspace/project/" + name + "/version"));
    auto saved = ProjectSerializer{}.load(project->filePath());
    ASSERT_NE(saved, nullptr);
    EXPECT_EQ(saved->name(), name.toStdString());
    ASSERT_EQ(saved->binItems().size(), 1u);
    EXPECT_EQ(saved->binItems().front().id, 64u);
    EXPECT_EQ(saved->binItems().front().displayName, "Voice");
    ASSERT_EQ(saved->binFolders().size(), 1u);
    EXPECT_FALSE(saved->binFolders().front().expanded);
    EXPECT_EQ(saved->binFolders().front().name, "Takes");
    EXPECT_TRUE(commands.undo());
    EXPECT_TRUE(project->isModified());
    services.askUnsaved = [] { return QMessageBox::Save; };
    controller.setSaveServices(services);
    EXPECT_TRUE(controller.checkUnsavedChanges());
    EXPECT_EQ(prompts, 2);
    EXPECT_FALSE(project->isModified());
    EXPECT_TRUE(commands.canRedo());
}

TEST_F(MainWindowTest, SaveAsOutsideLibraryUsesExactSelectedPath)
{
    QTemporaryDir external;
    ASSERT_TRUE(external.isValid());
    const auto chosen = external.filePath("Episode.RTP");
    QFile image(external.filePath("Episode.png"));
    ASSERT_TRUE(image.open(QIODevice::WriteOnly));
    ASSERT_EQ(image.write("original media"), 14);
    image.close();
    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    auto& controller = mw.projectController();
    // A project auto-created from the first sequence can fail to save due
    // to a collision. It must stay untitled and require a fresh destination.
    const auto existing = projects.filePath("Existing/Existing.rtp");
    ASSERT_TRUE(QDir().mkpath(QFileInfo(existing).absolutePath()));
    ASSERT_TRUE(ProjectSerializer{}.save(*Project::createNew("Keep me"), existing.toStdWString()));
    controller.refreshProjectsList();
    mw.timelineWorkspace()->autoProjectCreated(Project::createNew("Existing").release());
    ASSERT_NE(mw.currentProject(), nullptr);
    ASSERT_TRUE(mw.currentProject()->isModified());
    ASSERT_TRUE(mw.currentProject()->filePath().empty());
    auto unchanged = ProjectSerializer{}.load(existing.toStdWString());
    ASSERT_NE(unchanged, nullptr);
    EXPECT_EQ(unchanged->name(), "Keep me");

    ProjectController::SaveServices services;
    services.askUnsaved = [] { return QMessageBox::Cancel; };
    services.choosePath = [&] { return external.filePath("Existing.rtp"); };
    controller.setSaveServices(services);
    EXPECT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Failed);
    EXPECT_FALSE(QFileInfo::exists(external.filePath("Existing.rtp")));
    services.choosePath = [chosen] { return chosen; };
    controller.setSaveServices(services);
    auto result = controller.saveProject();
    ASSERT_EQ(result.status, ProjectController::SaveStatus::Saved) << result.error.toStdString();
    EXPECT_EQ(result.path, chosen);
    EXPECT_TRUE(QFileInfo::exists(chosen));
    EXPECT_FALSE(QFileInfo::exists(external.filePath("Episode")));
    EXPECT_TRUE(appSettings().value("ExternalProjects").toStringList().contains(chosen));
    EXPECT_TRUE(image.open(QIODevice::ReadOnly));
    EXPECT_EQ(image.readAll(), QByteArray("original media"));
    EXPECT_FALSE(mw.currentProject()->isModified());
    commands.execute(std::make_unique<LambdaCommand>("Edit after Save As", [] {}, [] {}));
    EXPECT_TRUE(mw.currentProject()->isModified());
    EXPECT_FALSE(controller.checkUnsavedChanges());
}

namespace rt {
// Keep the emergency write and startup paths testable without a real GPU
// failure, process restart or access to the user's crash marker.
struct ProjectRecoveryTestAccess {
    static void configure(ProjectController& controller, const QString& root)
    {
        controller.m_untitledRoot = root;
    }
    static void restart(ProjectController& controller) { controller.recoverPendingSnapshot(); }
    static std::filesystem::path emergency(ProjectController& controller)
    {
        return controller.saveGpuRecoverySnapshot();
    }
    static void beginWrite(ProjectController& controller) { controller.startRecoveryWrite(); }
    static void join(ProjectController& controller) { controller.m_recoveryWriter.join(); }
};
} // namespace rt

namespace {
bool waitForRecovery(ProjectController& controller)
{
    return QTest::qWaitFor([&] { return !controller.recoveryPending(); }, 15000);
}

struct RecoveryDialogs {
    QTimer timer;
    QStringList messages;
    QString chosenFile;
    int rows = 0;
    bool accept = true;

    RecoveryDialogs()
    {
        QObject::connect(&timer, &QTimer::timeout, &timer, [this] {
            auto* modal = QApplication::activeModalWidget();
            if (!modal) return;
            if (auto* box = qobject_cast<QMessageBox*>(modal)) {
                messages << box->text();
                if (auto* button = box->button(accept ? QMessageBox::Yes : QMessageBox::No))
                    button->click();
                else
                    box->reject();
                return;
            }
            auto* list = modal->findChild<QListWidget*>("RecoveryCopies");
            auto* dialog = qobject_cast<QDialog*>(modal);
            if (!list || !dialog) return;
            rows = list->count();
            for (int i = 0; i < rows; ++i) {
                if (QFileInfo(list->item(i)->data(Qt::UserRole).toString()) == QFileInfo(chosenFile)) {
                    list->setCurrentRow(i);
                    dialog->accept();
                    return;
                }
            }
            dialog->reject();
        });
        timer.start(10);
    }
};
} // namespace

TEST_F(MainWindowTest, ProjectLibrarySameNamesUnpinAndRestoreExactFiles)
{
    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    auto& controller = mw.projectController();
    const auto flat = projects.filePath("Film.rtp");
    const auto other = projects.filePath("Managed/Film.rtp");
    const auto sibling = projects.filePath("Managed/Sibling.rtp");
    QTemporaryDir external(projects.path() + "-external-XXXXXX");
    ASSERT_TRUE(external.isValid());
    const auto outside = external.filePath("Film.rtp");
    ASSERT_TRUE(QDir(projects.path()).mkdir("Managed"));
    const auto image = projects.filePath("Managed/Film.png");
    for (const auto& path : {other, sibling, flat, outside})
        ASSERT_TRUE(ProjectSerializer{}.saveNew(*Project::createNew("Film"), QFileInfo(path).filesystemFilePath()));
    for (const auto& path : {image, other + ".bak", flat + ".bak"}) {
        QFile data(path);
        ASSERT_TRUE(data.open(QIODevice::WriteOnly));
        ASSERT_EQ(data.write("media"), 5);
    }
    auto project = ProjectSerializer{}.load(QFileInfo(flat).filesystemFilePath());
    ASSERT_TRUE(project);
    project->setFilePath(QFileInfo(flat).filesystemFilePath());
    ASSERT_TRUE(controller.setCurrentProject(std::move(project)));
    auto* live = mw.currentProject();
    live->setModified(true);
    const auto digest = library::projectDigest(other);
    controller.addToRecentFiles(outside);
    controller.refreshProjectsList();
    EXPECT_TRUE(QFile::exists(flat));
    EXPECT_FALSE(QDir(projects.filePath("Film")).exists());
    EXPECT_TRUE(mw.projectPanel()->projectFilePath("Film").isEmpty());
    RecoveryDialogs dialogs;
    int saves = 0;
    ProjectController::SaveServices services;
    services.askUnsaved = [&] { ++saves; return QMessageBox::Cancel; };
    controller.setSaveServices(services);
    dialogs.accept = false;
    mw.projectPanel()->deleteProject("Film", other);
    EXPECT_EQ(library::projectDigest(other), digest);
    dialogs.accept = true;
    mw.projectPanel()->deleteProject("Film", outside);
    EXPECT_TRUE(QFile::exists(outside));
    EXPECT_TRUE(appSettings().value("ExternalProjects").toStringList().isEmpty());
    EXPECT_TRUE(appSettings().value("RecentFiles").toStringList().isEmpty());
    mw.projectPanel()->deleteProject("Film", other);
    ASSERT_FALSE(dialogs.messages.isEmpty());
    EXPECT_TRUE(dialogs.messages.last().contains(QDir::toNativeSeparators(other)));
    EXPECT_FALSE(QFile::exists(other));
    EXPECT_EQ(saves, 0);
    ASSERT_EQ(mw.currentProject(), live);
    EXPECT_TRUE(live->isModified());
    EXPECT_TRUE(QFile::exists(flat));
    EXPECT_TRUE(QFile::exists(sibling));
    for (const auto& path : {image, other + ".bak", flat + ".bak"}) {
        QFile data(path);
        ASSERT_TRUE(data.open(QIODevice::ReadOnly));
        EXPECT_EQ(data.readAll(), "media");
    }
    ASSERT_EQ(library::archivedProjects(projects.path()).size(), 1);
    QObject::connect(&dialogs.timer, &QTimer::timeout, &mw, [] {
        if (auto* input = qobject_cast<QInputDialog*>(QApplication::activeModalWidget()))
            input->accept();
    });
    mw.projectPanel()->restoreProjectRequested();
    EXPECT_EQ(library::projectDigest(other), digest);
    EXPECT_TRUE(library::archivedProjects(projects.path()).isEmpty());
    mw.projectPanel()->renameProject("Film", "Revised", other);
    EXPECT_FALSE(QFile::exists(other));
    EXPECT_EQ(library::projectDigest(projects.filePath("Managed/Revised.rtp")), digest);
    EXPECT_TRUE(QFile::exists(image));
    EXPECT_TRUE(QFile::exists(other + ".bak"));
    EXPECT_EQ(mw.currentProject(), live);
    EXPECT_EQ(live->name(), "Film");
    EXPECT_EQ(live->filePath(), QFileInfo(flat).filesystemFilePath());
    EXPECT_EQ(saves, 0);
}

TEST_F(MainWindowTest, ProjectLibraryCurrentMoveAndFailedOrCancelledRemovalKeepLiveState)
{
    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    auto& controller = mw.projectController();
    const auto flat = projects.filePath("Take.rtp");
    const auto moved = projects.filePath("Take/Take.rtp");
    auto project = Project::createNew("Take");
    project->setFilePath(QFileInfo(flat).filesystemFilePath());
    ASSERT_TRUE(ProjectSerializer{}.saveNew(*project, project->filePath()));
    ASSERT_TRUE(controller.setCurrentProject(std::move(project)));
    auto* live = mw.currentProject();
    auto* timeline = mw.timeline();
    controller.refreshProjectsList();
    RecoveryDialogs dialogs;
    mw.projectPanel()->moveProjectToFolder(flat);
    ASSERT_EQ(mw.currentProject(), live);
    ASSERT_EQ(live->filePath(), QFileInfo(moved).filesystemFilePath());
    EXPECT_TRUE(ProjectSerializer{}.load(live->filePath()));
    EXPECT_FALSE(QFile::exists(flat));
    live->setModified(true);
    ProjectController::SaveServices services;
    int prompts = 0;
    services.askUnsaved = [&] { ++prompts; return QMessageBox::Cancel; };
    controller.setSaveServices(services);
    mw.projectPanel()->deleteProject("Take", moved);
    EXPECT_EQ(prompts, 1);
    EXPECT_TRUE(QFile::exists(moved));
    ASSERT_EQ(mw.currentProject(), live);
    ASSERT_EQ(mw.timeline(), timeline);

    const QString recovery = projects.filePath(".roundtable-recovery");
    ASSERT_TRUE(QDir().rename(recovery, recovery + "-saved"));
    QFile blocked(recovery);
    ASSERT_TRUE(blocked.open(QIODevice::WriteOnly));
    blocked.close();
    services.askUnsaved = [&] { ++prompts; return QMessageBox::Discard; };
    controller.setSaveServices(services);
    mw.projectPanel()->deleteProject("Take", moved);
    EXPECT_EQ(prompts, 2);
    ASSERT_EQ(mw.currentProject(), live);
    EXPECT_TRUE(live->isModified());
    EXPECT_EQ(mw.timeline(), timeline);
    EXPECT_TRUE(QFile::exists(moved));
    ASSERT_TRUE(blocked.rename(recovery + "-obstacle"));
    services.askUnsaved = [&] { ++prompts; return QMessageBox::Save; };
    controller.setSaveServices(services);
    live->setShow("Saved before removal");
    mw.projectPanel()->deleteProject("Take", moved);
    EXPECT_EQ(prompts, 3);
    EXPECT_FALSE(QFile::exists(moved));
    EXPECT_EQ(mw.currentProject(), nullptr);
    EXPECT_EQ(mw.timeline(), nullptr);
    const auto entries = library::archivedProjects(projects.path());
    ASSERT_EQ(entries.size(), 1);
    ASSERT_TRUE(library::restoreProject(projects.path(), entries.first()).isEmpty());
    const auto restored = ProjectSerializer{}.load(QFileInfo(moved).filesystemFilePath());
    ASSERT_TRUE(restored);
    EXPECT_EQ(restored->show(), "Saved before removal");
}

TEST_F(MainWindowTest, OpeningAProjectDrawsItsSequenceAtItsOwnSize)
{
    PlaybackController playback;
    MainWindow mw;
    mw.setPlaybackController(&playback);
    mw.buildPanels();
    const auto size = [&] {
        return std::pair{mw.programMonitor()->outputWidth(), mw.programMonitor()->outputHeight()};
    };
    auto project = Project::createNew("Shorts");
    project->sequence(0)->settings().setResolution({3840, 2160});
    project->addSequence("Vertical")->settings().setResolution({1080, 1920});
    project->setActiveSequence(1);
    ASSERT_TRUE(mw.projectController().setCurrentProject(std::move(project)));
    EXPECT_EQ(size(), std::pair(1080u, 1920u));
    mw.switchSequence(0);
    EXPECT_EQ(size(), std::pair(3840u, 2160u));
    ASSERT_TRUE(mw.projectController().setCurrentProject(Project::createNew("Next")));
    EXPECT_EQ(size(), std::pair(1920u, 1080u));
}

TEST_F(MainWindowTest, SavingNeverWaitsForItsThumbnail)
{
    if (!GpuContext::get().init()) GTEST_SKIP() << "No Vulkan device";
    struct GpuDown { ~GpuDown() { GpuContext::get().shutdown(); } } gpuDown;
    MediaPool pool(std::make_shared<FrameCache>(256ull * 1024 * 1024));
    pool.onGpuContextReady();
    PlaybackController playback;
    MainWindow mw;
    mw.setPlaybackController(&playback);
    mw.setMediaPool(&pool);
    mw.buildPanels();
    auto& controller = mw.projectController();
    const auto open = [&](const QString& file, uint32_t color) {
        auto project = Project::createNew(QFileInfo(file).completeBaseName().toStdString());
        project->setFilePath(QFileInfo(file).filesystemFilePath());
        auto clip = std::make_unique<GraphicClip>();
        clip->setDuration(10 * kTicksPerSecond);
        auto* shape = clip->addShapeLayer(ShapeType::Rectangle);
        shape->setShapeWidth(4000.0f);
        shape->setShapeHeight(4000.0f);
        shape->appearance().fills = {FillEntry{color}};
        project->timeline()->addVideoTrack("Color")->addClip(std::move(clip));
        QDir().mkpath(QFileInfo(file).absolutePath());
        return controller.setCurrentProject(std::move(project));
    };
    const auto picture = [](const QString& file) { return file + ".thumbnail.png"; };
    const auto center = [&](const QString& file) {
        const auto image = ProjectPanel::readThumbnail(file);
        return image.isNull() ? QColor() : image.pixelColor(image.rect().center());
    };
    const auto save = [&] { return controller.saveProject().status == ProjectController::SaveStatus::Saved; };

    // Something else keeps the compositor to itself, as playback does.
    const QString red = projects.filePath("Red/Red.rtp");
    ASSERT_TRUE(open(red, 0xFFFF0000u));
    std::promise<void> taken, release;
    std::thread busy([&, released = release.get_future()] {
        std::lock_guard lock(mw.timelineWorkspace()->compositeService()->compositeMutex());
        taken.set_value();
        released.wait_for(std::chrono::seconds(10));
    });
    taken.get_future().wait();
    QElapsedTimer clock;
    clock.start();
    EXPECT_TRUE(save());
    EXPECT_LT(clock.elapsed(), 5000);
    EXPECT_FALSE(QFile::exists(picture(red)));
    release.set_value();
    busy.join();
    ASSERT_TRUE(QTest::qWaitFor([&] { return QFile::exists(picture(red)); }, 10000));
    EXPECT_EQ(center(red), QColor(Qt::red));

    // Saved while playing: drawn once it stops.
    ASSERT_TRUE(QFile::remove(picture(red)));
    playback.play();
    ASSERT_TRUE(playback.isPlaying());
    EXPECT_TRUE(save());
    QTest::qWait(200);
    EXPECT_FALSE(QFile::exists(picture(red)));
    playback.pause();
    ASSERT_TRUE(QTest::qWaitFor([&] { return QFile::exists(picture(red)); }, 10000));

    // Still waiting when another project opens: it is of the one that was saved.
    ASSERT_TRUE(QFile::remove(picture(red)));
    playback.play();
    EXPECT_TRUE(save());
    QTemporaryDir elsewhere;
    ASSERT_TRUE(elsewhere.isValid());
    const QString blue = elsewhere.filePath("Blue.rtp");
    ASSERT_TRUE(open(blue, 0xFF0000FFu));
    EXPECT_EQ(center(red), QColor(Qt::red));

    // External projects also get a tagged thumbnail. A legacy PNG remains untouched.
    const auto legacy = elsewhere.filePath("Blue.png");
    QImage source(16, 12, QImage::Format_ARGB32);
    source.fill(Qt::green);
    ASSERT_TRUE(source.save(legacy));
    EXPECT_EQ(center(blue), QColor(Qt::green));
    ASSERT_TRUE(save());
    ASSERT_TRUE(QTest::qWaitFor([&] { return ProjectPanel::isProjectThumbnail(picture(blue)); }, 10000));
    EXPECT_EQ(center(blue), QColor(Qt::blue));
    EXPECT_EQ(QImage(legacy).pixelColor(0, 0), QColor(Qt::green));

    // A freshly added source has no cached frame. The single thumbnail
    // draw still needs to decode it, even without a monitor repaint.
    const auto cold = elsewhere.filePath("Cold.rtp");
    auto project = Project::createNew("Cold");
    project->setFilePath(QFileInfo(cold).filesystemFilePath());
    auto clip = std::make_unique<VideoClip>(legacy.toStdString());
    clip->setSourceResolution(source.width(), source.height());
    clip->setSourceFps(25.0);
    clip->setDuration(kTicksPerSecond);
    project->timeline()->addVideoTrack("Source")->addClip(std::move(clip));
    ASSERT_TRUE(controller.setCurrentProject(std::move(project)));
    ASSERT_TRUE(save());
    ASSERT_TRUE(QTest::qWaitFor([&] { return ProjectPanel::isProjectThumbnail(picture(cold)); }, 10000));
    EXPECT_GT(center(cold).green(), 240);
}

TEST_F(MainWindowTest, ScriptListCanBeResizedAndRemembersHeight)
{
    auto makeSidebar = [](AudioSync& sync) {
        auto* files = sync.findChild<QListWidget*>("ImportedRecordings");
        auto* stack = qobject_cast<QStackedWidget*>(files->parentWidget()->parentWidget());
        auto* sidebar = new review::SourceSidebar(&sync, stack);
        sidebar->setParent(&sync);
        sidebar->resize(324, 740);
        sync.resize(1280, 800);
        sync.show();
        sidebar->show();
        sidebar->raise();
        QApplication::processEvents();
        return sidebar;
    };
    AudioSync sync;
    auto* sidebar = makeSidebar(sync);
    auto* list = sidebar->findChild<QListWidget*>("ScriptSessions");
    auto* grip = sidebar->findChild<QWidget*>("ScriptHeightGrip");
    ASSERT_TRUE(list && grip);
    const int initial = list->height();
    EXPECT_GE(initial, 3 * 48);
    const auto start = grip->rect().center();
    QTest::mousePress(grip, Qt::LeftButton, Qt::NoModifier, start);
    QTest::mouseMove(grip, start + QPoint(0, 140));
    QTest::mouseRelease(grip, Qt::LeftButton, Qt::NoModifier, start);
    EXPECT_EQ(list->height(), initial + 140);
    AudioSync second;
    auto* reopened = makeSidebar(second);
    EXPECT_EQ(reopened->findChild<QListWidget*>("ScriptSessions")->height(), initial + 140);
    QTest::keyClick(grip, Qt::Key_Up);
    EXPECT_EQ(list->height(), initial + 140 - 48);
    QTest::mouseDClick(grip, Qt::LeftButton);
    EXPECT_EQ(list->height(), initial);
    EXPECT_EQ(appSettings().value("ScriptSync/SessionListHeight").toInt(), initial);
}

// Opt-in smoke test with a real portrait recording, no edits to a user project.
TEST_F(MainWindowTest, ScriptSyncRecordingToNewSequence)
{
    const auto path = qEnvironmentVariable("ROUNDTABLE_TEST_FRAMING_SAMPLE");
    if (path.isEmpty()) GTEST_SKIP() << "Set ROUNDTABLE_TEST_FRAMING_SAMPLE to a 5.2s or longer recording";
    Theme::apply();
    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    ASSERT_TRUE(mw.projectController().setCurrentProject(Project::createNew("Framing")));
    auto* project = mw.currentProject();
    const auto count = project->sequenceCount();
    project->defaultSettings().setFrameRate(60);
    mw.setCurrentPage(Page::Audio);
    mw.resize(1660, 1000);
    mw.show();
    auto* sync = mw.audioSync();
    // Exercise the same Recordings sidebar installed by the desktop workspace.
    auto* files = sync->findChild<QListWidget*>("ImportedRecordings");
    ASSERT_TRUE(files);
    auto* side = qobject_cast<QStackedWidget*>(files->parentWidget()->parentWidget());
    auto* rail = sync->findChild<QWidget*>("AudioIconRail");
    ASSERT_TRUE(side && rail);
    auto* sidebar = new review::SourceSidebar(sync,side);
    sidebar->setFixedWidth(324);
    delete sync->layout()->replaceWidget(rail,sidebar);
    rail->hide();
    sidebar->show();
    const char* html = "<html><body><table><tr><td>SHOT</td><td>ACTION</td><td>SCRIPT</td></tr>"
        "<tr><td>WIDE</td><td></td><td>Welcome to the show.</td></tr>"
        "<tr><td>CLOSE-UP</td><td></td><td>Here is what happened this week.</td></tr>"
        "<tr><td>WIDE</td><td></td><td>Now for the next story.</td></tr></table></body></html>";
    ASSERT_TRUE(sync->loadScript(html, "framing-smoke"));
    sync->pipeline().background = qEnvironmentVariable("ROUNDTABLE_TEST_FRAMING_BACKGROUND").toStdString();
    sync->pipeline().noTemplate = true;
    ASSERT_TRUE(sync->importAudio(path.toStdString()));
    const double starts[] = {3.6, 0.0, 1.9};
    const auto shots = sync->showShots();
    ASSERT_EQ(shots.size(), 3u);
    std::vector<SyncClip> takes;
    for (size_t i=0; i<shots.size(); ++i) {
        SyncClip take;
        take.id = static_cast<int>(i)+1;
        take.sourceFile = path.toStdString();
        take.character = kShotScriptCharacter;
        take.start = starts[i];
        take.end = take.start + 1.5;
        take.transcript = take.editedText = shots[i].dialogue;
        take.matchState = 2;
        take.confidence = 1;
        take.scriptLineNumber = shots[i].lineNumber;
        takes.push_back(take);
    }
    const auto output = qEnvironmentVariable("ROUNDTABLE_TEST_FRAMING_CAPTURES");
    auto* edit = sync->findChild<QPushButton*>("videoFraming");
    ASSERT_TRUE(edit && edit->isVisible() && edit->isEnabled());
    EXPECT_TRUE(sidebar->isAncestorOf(edit));
    ASSERT_EQ(files->selectedItems().size(),1);
    EXPECT_EQ(files->selectedItems().front()->data(Qt::UserRole).toString(),path);
    EXPECT_TRUE(edit->toolTip().contains(path));
    QTimer poll;
    bool applied = false;
    int attempts = 0;
    QObject::connect(&poll, &QTimer::timeout, &mw, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        if (++attempts > 150) { dialog->reject(); return; }
        if (auto* picker = qobject_cast<QInputDialog*>(dialog)) {
            if (auto* combo = picker->findChild<QComboBox*>())
                combo->setCurrentIndex(combo->count()-1);
            picker->accept();
        } else if (auto* zoom = dialog->findChild<QDoubleSpinBox*>("closeZoom")) {
            if (!zoom->isEnabled()) return;
            if (!dialog->property("changedZoom").toBool()) {
                const auto initial = zoom->value();
                zoom->setValue(initial+2);
                QTest::keyClick(zoom,Qt::Key_Z,Qt::ControlModifier);
                EXPECT_EQ(zoom->value(),initial);
                QTest::keyClick(zoom,Qt::Key_Y,Qt::ControlModifier);
                EXPECT_NEAR(zoom->value(),initial+2,1e-6);
                dialog->setProperty("changedZoom",true);
                return;
            }
            auto* button = dialog->findChild<QPushButton*>("applyFraming");
            if (!button || !button->isEnabled() || attempts < 8) return;
            if (!output.isEmpty()) EXPECT_TRUE(dialog->grab().save(output + "/framing-dialog.png"));
            applied = true;
            button->click();
        } else {
            if (auto* box = qobject_cast<QMessageBox*>(dialog))
                ADD_FAILURE() << box->text().toStdString();
            dialog->reject();
        }
    });
    poll.start(60);
    edit->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return applied; }, 12000));
    ASSERT_TRUE(sync->pipelineView().direct.recordings.contains(path.toStdString()));
    EXPECT_TRUE(sync->pipelineView().direct.shots.empty());
    sync->setClipsForTesting(takes);
    sync->finishCardBuild();
    QTest::qWait(1400);
    if (!output.isEmpty()) EXPECT_TRUE(sync->grab().save(output + "/framing-page.png"));
    auto* submit = sync->findChild<QPushButton*>("syncToTimeline");
    ASSERT_TRUE(submit && submit->isEnabled());
    submit->click();
    poll.stop();
    ASSERT_EQ(project->sequenceCount(), count + 1);
    ASSERT_EQ(mw.currentPage(), Page::Timeline);
    auto* sequence = project->timeline();
    ASSERT_EQ(sequence, project->sequence(count));
    commands.undo();
    EXPECT_EQ(project->sequenceCount(), count);
    commands.redo();
    ASSERT_EQ(project->timeline(), sequence);

    if (!qEnvironmentVariableIsSet("ROUNDTABLE_TEST_FRAMING_PLAYBACK")) return;
    ASSERT_TRUE(GpuContext::get().init());
    struct Shutdown { ~Shutdown() { GpuContext::get().shutdown(); } } shutdown;
    for (const auto tier : {ResolutionTier::Half, ResolutionTier::Full}) {
        auto cache = std::make_shared<FrameCache>(1024ull * 1024 * 1024);
        MediaPool pool(cache);
        pool.onGpuContextReady();
        const auto handle = pool.open(path.toStdString());
        ASSERT_NE(handle, InvalidMedia);
        const auto info = pool.getInfo(handle);
        ASSERT_TRUE(info && info->fps > 0);
        CompositeService compositor;
        compositor.setTimeline(sequence);
        compositor.setMediaPool(&pool);
        compositor.setPlaybackTier(tier);
        pool.setProjectFps(60);
        RenderRequest request;
        request.outputWidth = 1920;
        request.outputHeight = 1080;
        request.quality = tier == ResolutionTier::Full ? RenderQuality::Full : RenderQuality::Half;
        request.preferGpuOutput = true;
        request.timelineTick = 0;
        for (int i=0; i<50; ++i) {
            if (compositor.renderFrame(request).status == RenderResultStatus::Ready) break;
            QTest::qWait(20);
        }
        compositor.prewarmPlaybackResources(0,1920,1080);
        QTest::qWait(400);
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        int ready = 0, cached = 0, late = 0;
        for (int frame=0; frame<270; ++frame) {
            const auto deadline = start + std::chrono::microseconds(frame*1000000/60);
            std::this_thread::sleep_until(deadline);
            request.timelineTick = frame*kTicksPerSecond/60;
            const auto source = std::llround((starts[frame/90]+(frame%90)/60.0)*info->fps);
            if (pool.isFrameCached(handle,source,tier)) ++cached;
            if (compositor.renderFrame(request).status == RenderResultStatus::Ready) ++ready;
            if (Clock::now() > deadline + std::chrono::microseconds(16667)) ++late;
        }
        std::cout << "SYNC_PROFILE " << (tier == ResolutionTier::Half ? "half" : "full")
                  << " frames=270 ready=" << ready << " exactCachedBeforeRequest=" << cached
                  << " missedDeadline=" << late << std::endl;
    }
}

TEST_F(MainWindowTest, AudioSyncInvalidOpenKeepsLiveEditsAndCopiesOriginalBytes)
{
    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    auto& controller = mw.projectController();
    ASSERT_TRUE(controller.setCurrentProject(Project::createNew("Live")));
    ASSERT_TRUE(mw.audioSync()->loadScript("ALICE: Retain my edits.\n", "memory://live"));
    mw.audioSync()->pipeline().seed = 135;
    auto* live = mw.currentProject();
    live->setModified(true);
    const auto before = mw.audioSync()->serializeToBlob();
    const auto source = projects.filePath("Future/Future.rtp");
    ASSERT_TRUE(QDir(projects.path()).mkpath("Future"));
    auto incoming = Project::createNew("Future");
    incoming->setAudioSyncBlob({9, 0, 0, 0, 42, 0, 0, 0, 99});
    ASSERT_TRUE(ProjectSerializer{}.saveNew(*incoming, QFileInfo(source).filesystemFilePath()));
    auto bytes = [](const QString& path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    };
    const auto original = bytes(source);
    ASSERT_FALSE(original.isEmpty());

    const auto copy = projects.filePath("Preserved.rtp");
    ProjectController::SaveServices services;
    services.askUnsaved = [] { return QMessageBox::Discard; };
    services.choosePath = [copy] { return copy; };
    controller.setSaveServices(std::move(services));
    QTimer timer;
    int prompts = 0;
    bool collision = false;
    QObject::connect(&timer, &QTimer::timeout, &timer, [&] {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!box) return;
        for (auto* button : box->buttons()) {
            if (box->buttonRole(button) == QMessageBox::ActionRole) {
                ++prompts;
                button->click();
                return;
            }
        }
        collision = box->windowTitle().contains("Could not save copy");
        box->reject();
    });
    timer.start(10);
    controller.onOpenRecentProjectFromPanel(source);
    ASSERT_TRUE(QTest::qWaitFor([&] { return QFileInfo::exists(copy); }, 15000));
    EXPECT_EQ(bytes(copy), original);
    ASSERT_EQ(mw.currentProject(), live);
    EXPECT_EQ(mw.audioSync()->serializeToBlob(), before);
    EXPECT_TRUE(live->isModified());

    // A destination which already exists must never be replaced.
    QFile protectedCopy(copy);
    ASSERT_TRUE(protectedCopy.open(QIODevice::WriteOnly | QIODevice::Truncate));
    ASSERT_EQ(protectedCopy.write("existing"), 8);
    protectedCopy.close();
    controller.onOpenProjectFromPanel("Future");
    ASSERT_TRUE(QTest::qWaitFor([&] { return collision; }, 15000));
    EXPECT_EQ(prompts, 2);
    EXPECT_EQ(bytes(copy), QByteArray("existing"));
    EXPECT_EQ(bytes(source), original);
    ASSERT_EQ(mw.currentProject(), live);
    EXPECT_EQ(mw.audioSync()->serializeToBlob(), before);
    EXPECT_TRUE(live->isModified());
}

TEST_F(MainWindowTest, AudioSyncUneditedLegacyBytesSurviveSaveAndRecovery)
{
    BinaryWriter w;
    w.writeU32(4);
    w.writeU32(1);
    w.writeString("memory://episode");
    w.writeString("memory://episode");
    w.writeString("Episode");
    w.writeString("memory://episode");
    w.writeString("ALICE: Saved in version four.\n");
    w.writeU32(0);
    w.writeU8(1);
    for (int i = 0; i < 3; ++i) w.writeU8(0);
    w.writeString("");
    w.writeU32(0);
    w.writeU32(0);
    ASSERT_TRUE(QDir(projects.path()).mkpath("Episode"));
    const auto path = QFileInfo(projects.filePath("Episode/Episode.rtp")).filesystemFilePath();
    auto project = Project::createNew("Episode");
    project->setAudioSyncBlob(w.data());
    ProjectSerializer serializer;
    ASSERT_TRUE(serializer.saveNew(*project, path));

    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    auto& controller = mw.projectController();
    auto loaded = serializer.load(path);
    ASSERT_TRUE(loaded);
    ASSERT_TRUE(controller.setCurrentProject(std::move(loaded)));
    ASSERT_EQ(mw.audioSync()->scriptLineCount(), 1);
    const auto modern = mw.audioSync()->serializeToBlob();
    ASSERT_NE(modern, w.data());
    int prompts = 0;
    ProjectController::SaveServices services;
    services.askUnsaved = [&] { ++prompts; return QMessageBox::Cancel; };
    controller.setSaveServices(std::move(services));
    EXPECT_TRUE(controller.checkUnsavedChanges());
    controller.onAutoSave();
    ASSERT_TRUE(waitForRecovery(controller));
    EXPECT_TRUE(AutoSave::listAutoSaves(path).empty());
    mw.currentProject()->setShow("Non-audio change");
    mw.currentProject()->setModified(true);
    controller.onAutoSave();
    ASSERT_TRUE(waitForRecovery(controller));
    const auto copies = AutoSave::listAutoSaves(path);
    ASSERT_EQ(copies.size(), 1u);
    auto recovered = serializer.load(copies.front().path);
    ASSERT_TRUE(recovered);
    EXPECT_EQ(recovered->audioSyncBlob(), w.data());
    ASSERT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Saved);
    auto saved = serializer.load(path);
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->audioSyncBlob(), w.data());
    EXPECT_TRUE(controller.checkUnsavedChanges());
    EXPECT_EQ(prompts, 0);

    mw.audioSync()->pipeline().seed = 1234;
    EXPECT_FALSE(controller.checkUnsavedChanges());
    EXPECT_EQ(prompts, 1);
    const auto edited = mw.audioSync()->serializeToBlob();
    ASSERT_NE(edited, modern);
    ASSERT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Saved);
    saved = serializer.load(path);
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->audioSyncBlob(), edited);
    EXPECT_TRUE(controller.checkUnsavedChanges());
}

TEST_F(MainWindowTest, AudioSyncRecoverySkipsInvalidInnerDataWithoutRemovingTheCopy)
{
    const auto owner = QFileInfo(projects.filePath("Owner.rtp")).filesystemFilePath();
    const auto folder = AutoSave::autoSaveFolder(owner);
    ASSERT_TRUE(std::filesystem::create_directories(folder));
    AudioSync panel;
    ASSERT_TRUE(panel.loadScript("ALICE: Keep the earlier session.\n", "memory://first"));
    const auto bytes = panel.serializeToBlob();
    auto project = Project::createNew("Owner");
    project->setAudioSyncBlob(bytes);
    const auto first = AutoSave::makeTimestampedPath(folder, "Owner");
    ASSERT_TRUE(ProjectSerializer{}.saveNew(*project, first));
    auto broken = bytes;
    broken.pop_back(); // Valid AudioSync header, truncated nested pipeline.
    project->setAudioSyncBlob(broken);
    const auto last = AutoSave::makeTimestampedPath(folder, "Owner");
    ASSERT_TRUE(ProjectSerializer{}.saveNew(*project, last));
    auto settings = appSettings();
    settings.setValue("GpuRecovery/pendingFile", QFileInfo(last).absoluteFilePath());
    settings.setValue("GpuRecovery/originalProjectPath", QFileInfo(owner).absoluteFilePath());

    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    RecoveryDialogs dialogs;
    ProjectRecoveryTestAccess::restart(mw.projectController());
    ASSERT_EQ(dialogs.messages.size(), 1);
    EXPECT_TRUE(dialogs.messages.first().contains("earlier copy"));
    ASSERT_TRUE(mw.currentProject());
    EXPECT_TRUE(mw.currentProject()->isModified());
    EXPECT_EQ(mw.currentProject()->audioSyncBlob(), bytes);
    EXPECT_EQ(mw.audioSync()->serializeToBlob(), bytes);
    auto preserved = ProjectSerializer{}.load(last);
    ASSERT_TRUE(preserved);
    EXPECT_EQ(preserved->audioSyncBlob(), broken);
}

TEST_F(MainWindowTest, RecoveryCoalescesBurstsAndIgnoresLateWritesAfterSaveOrSwitch)
{
    MainWindow mw;
    auto& controller = mw.projectController();
    const auto path = QFileInfo(projects.filePath("First.rtp")).filesystemFilePath();
    auto first = Project::createNew("First");
    first->setFilePath(path);
    controller.setCurrentProject(std::move(first));
    ASSERT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Saved);
    auto* project = mw.currentProject();
    appSettings().setValue("MaxAutoSaves", 2);
    project->setShow("At capture");
    project->setModified(true);
    ProjectRecoveryTestAccess::beginWrite(controller);
    ASSERT_TRUE(controller.recoveryPending());
    project->setShow("Latest edit");
    for (int i = 0; i < 30; ++i) controller.onAutoSave();
    ASSERT_TRUE(waitForRecovery(controller));
    auto entries = AutoSave::listAutoSaves(path);
    ASSERT_EQ(entries.size(), 2u);
    auto firstCopy = ProjectSerializer{}.load(entries.back().path);
    auto lastCopy = ProjectSerializer{}.load(entries.front().path);
    ASSERT_TRUE(firstCopy && lastCopy);
    EXPECT_EQ(firstCopy->show(), "At capture");
    EXPECT_EQ(lastCopy->show(), "Latest edit");
    EXPECT_TRUE(project->isModified());
    EXPECT_FALSE(appSettings().value("Recovery/verifiedFile").toString().isEmpty());

    // Hold delivery of the posted completion until after manual save.
    ProjectRecoveryTestAccess::beginWrite(controller);
    ProjectRecoveryTestAccess::join(controller);
    project->setShow("Manual revision");
    ASSERT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Saved);
    ASSERT_TRUE(waitForRecovery(controller));
    EXPECT_TRUE(appSettings().value("Recovery/verifiedFile").toString().isEmpty());
    EXPECT_FALSE(project->isModified());
    auto manual = ProjectSerializer{}.load(path);
    ASSERT_TRUE(manual);
    EXPECT_EQ(manual->show(), "Manual revision");

    project->setModified(true);
    ProjectRecoveryTestAccess::beginWrite(controller);
    ProjectRecoveryTestAccess::join(controller);
    controller.onAutoSave();
    controller.setCurrentProject(Project::createNew("Second"));
    ASSERT_TRUE(waitForRecovery(controller));
    EXPECT_EQ(mw.currentProject()->name(), "Second");
    EXPECT_FALSE(mw.currentProject()->isModified());
    EXPECT_TRUE(appSettings().value("Recovery/verifiedFile").toString().isEmpty());
}

TEST_F(MainWindowTest, RecoveryStartupSkipsCorruptNewestAndGuardsImmediateClose)
{
    const auto path = QFileInfo(projects.filePath("Episode.rtp")).filesystemFilePath();
    appSettings().setValue("LastProjectPath", projects.filePath("Unrelated.rtp"));
    {
        MainWindow mw;
        auto& controller = mw.projectController();
        auto project = Project::createNew("Episode");
        project->setFilePath(path);
        controller.setCurrentProject(std::move(project));
        ASSERT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Saved);
        for (const char* show : {"First", "Second"}) {
            mw.currentProject()->setShow(show);
            mw.currentProject()->setModified(true);
            controller.onAutoSave();
            ASSERT_TRUE(waitForRecovery(controller));
        }
        const auto entries = AutoSave::listAutoSaves(path);
        ASSERT_EQ(entries.size(), 2u);
        QFile broken(entries.front().path);
        ASSERT_TRUE(broken.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(broken.write("partial"), 7);
    }
    MainWindow restarted;
    auto& controller = restarted.projectController();
    RecoveryDialogs dialogs;
    ProjectRecoveryTestAccess::restart(controller);
    ASSERT_EQ(dialogs.messages.size(), 1);
    EXPECT_TRUE(dialogs.messages.first().contains("earlier copy"));
    ASSERT_NE(restarted.currentProject(), nullptr);
    EXPECT_EQ(restarted.currentProject()->filePath(), path);
    EXPECT_EQ(restarted.currentProject()->show(), "First");
    EXPECT_TRUE(restarted.currentProject()->isModified());
    EXPECT_EQ(AutoSave::listAutoSaves(path).size(), 2u);
    auto original = ProjectSerializer{}.load(path);
    ASSERT_TRUE(original);
    EXPECT_TRUE(original->show().empty());
    ProjectController::SaveServices services;
    services.askUnsaved = [] { return QMessageBox::Cancel; };
    controller.setSaveServices(std::move(services));
    QCloseEvent close;
    QApplication::sendEvent(&restarted, &close);
    EXPECT_FALSE(close.isAccepted());
    EXPECT_TRUE(restarted.currentProject()->isModified());
}

TEST_F(MainWindowTest, StandaloneAudioCancelPreservesStoreHistoryAndTimeline)
{
    CommandStack commands;
    Timeline timeline;
    timeline.setName("Existing timeline");
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.setTimeline(&timeline);
    mw.buildPanels();
    auto& controller = mw.projectController();
    ProjectRecoveryTestAccess::configure(controller, projects.filePath("Unsaved"));
    int prompts = 0;
    ProjectController::SaveServices services;
    services.askUnsaved = [&] { ++prompts; return QMessageBox::Cancel; };
    controller.setSaveServices(std::move(services));
    ASSERT_TRUE(controller.checkUnsavedChanges());
    ASSERT_FALSE(mw.currentProject());
    const auto store = mw.audioSync()->audioSessions();
    commands.execute(std::make_unique<AudioSessionCommand>("Audio edit", [] {}, [] {}));
    mw.audioSync()->pipeline().seed = 135;
    ASSERT_TRUE(store->hasUnsavedChanges());
    EXPECT_FALSE(controller.checkUnsavedChanges());
    EXPECT_EQ(prompts, 1);
    ASSERT_TRUE(mw.currentProject());
    EXPECT_TRUE(mw.currentProject()->filePath().empty());
    EXPECT_EQ(mw.currentProject()->audioSessions(), store);
    EXPECT_EQ(mw.audioSync()->audioSessions(), store);
    EXPECT_TRUE(store->hasUnsavedChanges());
    EXPECT_EQ(commands.undoCount(), 1u);
    ASSERT_EQ(mw.timeline(), mw.currentProject()->timeline());
    EXPECT_EQ(mw.timeline()->name(), "Existing timeline");
    EXPECT_EQ(mw.timeline()->id(), timeline.id());
}

TEST_F(MainWindowTest, StandaloneAudioRecoversBeforeFirstProjectOrScript)
{
    for (bool emergency : {false, true}) {
        SCOPED_TRACE(emergency);
        CommandStack commands;
        MainWindow mw;
        mw.setCommandStack(&commands);
        mw.buildPanels();
        auto& controller = mw.projectController();
        ProjectRecoveryTestAccess::configure(controller, projects.filePath(emergency ? "Gpu" : "Timer"));
        mw.audioSync()->pipeline().seed = emergency ? 137 : 136;
        const auto original = mw.audioSync()->serializeToBlob();
        ASSERT_FALSE(mw.currentProject());
        std::filesystem::path copy;
        if (emergency) {
            copy = ProjectRecoveryTestAccess::emergency(controller);
        } else {
            controller.onAutoSave();
            ASSERT_TRUE(waitForRecovery(controller));
            copy = QFileInfo(appSettings().value("Recovery/verifiedFile").toString()).filesystemFilePath();
        }
        ASSERT_FALSE(copy.empty());
        auto recovered = ProjectSerializer{}.load(copy);
        ASSERT_TRUE(recovered);
        EXPECT_EQ(recovered->audioSyncBlob(), original);
        EXPECT_TRUE(AudioSync::decodeBlob(recovered->audioSyncBlob()));
        ASSERT_TRUE(mw.currentProject());
        EXPECT_TRUE(mw.currentProject()->filePath().empty());
        EXPECT_TRUE(mw.audioSync()->hasUnsavedChanges());
    }
}

TEST_F(MainWindowTest, RecoveryUntitledSurvivesRestartAndStillNeedsSaveAs)
{
    const auto root = projects.filePath("Unsaved");
    QString copy;
    {
        MainWindow mw;
        auto& controller = mw.projectController();
        ProjectRecoveryTestAccess::configure(controller, root);
        controller.setCurrentProject(Project::createNew("Untitled"));
        mw.currentProject()->setModified(true);
        mw.currentProject()->setShow("No filename yet");
        controller.onAutoSave();
        ASSERT_TRUE(waitForRecovery(controller));
        copy = appSettings().value("Recovery/verifiedFile").toString();
        EXPECT_TRUE(QFileInfo::exists(copy));
        EXPECT_TRUE(mw.currentProject()->filePath().empty());
    }
    MainWindow restarted;
    auto& controller = restarted.projectController();
    ProjectRecoveryTestAccess::configure(controller, root);
    RecoveryDialogs dialogs;
    dialogs.accept = false;
    ProjectRecoveryTestAccess::restart(controller);
    EXPECT_EQ(restarted.currentProject(), nullptr);
    ASSERT_EQ(dialogs.messages.size(), 1);
    ProjectRecoveryTestAccess::restart(controller);
    EXPECT_EQ(dialogs.messages.size(), 1);
    dialogs.accept = true;
    dialogs.chosenFile = copy;
    controller.onRestoreFromAutoSave();
    ASSERT_EQ(dialogs.rows, 1);
    ASSERT_TRUE(restarted.currentProject());
    EXPECT_TRUE(restarted.currentProject()->filePath().empty());
    EXPECT_TRUE(restarted.currentProject()->isModified());
    EXPECT_EQ(restarted.currentProject()->show(), "No filename yet");
    ProjectController::SaveServices services;
    services.choosePath = [] { return QString{}; };
    controller.setSaveServices(std::move(services));
    EXPECT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Cancelled);
    EXPECT_TRUE(QFileInfo::exists(copy));
}

TEST_F(MainWindowTest, RecoveryGpuWinsOverPendingWorkerAndPreservesUntitledIdentity)
{
    const QString root = projects.filePath("Sessions");
    appSettings().setValue("MaxAutoSaves", 0);
    {
        MainWindow mw;
        auto& controller = mw.projectController();
        ProjectRecoveryTestAccess::configure(controller, root);
        controller.setCurrentProject(Project::createNew("New episode"));
        mw.currentProject()->setShow("Before");
        mw.currentProject()->setModified(true);
        ProjectRecoveryTestAccess::beginWrite(controller);
        mw.currentProject()->setShow("GPU failure");
        auto emergency = ProjectRecoveryTestAccess::emergency(controller);
        ASSERT_FALSE(emergency.empty());
        QCoreApplication::processEvents();
        EXPECT_TRUE(mw.currentProject()->filePath().empty());
        EXPECT_TRUE(mw.currentProject()->isModified());
        const auto owner = QFileInfo(appSettings().value("Recovery/identity").toString()).filesystemFilePath();
        const auto entries = AutoSave::listAutoSaves(owner);
        ASSERT_EQ(entries.size(), 1u);
        EXPECT_EQ(entries.front().path, emergency);
    }
    MainWindow restarted;
    auto& controller = restarted.projectController();
    ProjectRecoveryTestAccess::configure(controller, root);
    RecoveryDialogs dialogs;
    ProjectRecoveryTestAccess::restart(controller);
    EXPECT_TRUE(dialogs.messages.empty());
    ASSERT_TRUE(restarted.currentProject());
    EXPECT_TRUE(restarted.currentProject()->isModified());
    EXPECT_TRUE(restarted.currentProject()->filePath().empty());
    EXPECT_EQ(restarted.currentProject()->show(), "GPU failure");
    EXPECT_FALSE(appSettings().contains("GpuRecovery/pendingFile"));
}

TEST_F(MainWindowTest, RecoveryLegacyCopyRequiresSelectionAndCannotOverwriteOriginal)
{
    MainWindow mw;
    auto& controller = mw.projectController();
    const auto owner = QFileInfo(projects.filePath("Episode.rtp")).filesystemFilePath();
    auto project = Project::createNew("Episode");
    project->setFilePath(owner);
    controller.setCurrentProject(std::move(project));
    ASSERT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Saved);
    const auto shared = AutoSave::autoSaveFolder(owner).parent_path();
    ASSERT_TRUE(std::filesystem::create_directories(shared));
    const auto legacy = shared / "Episode 2025-01-02 at 10.11.12.rtp";
    auto snapshot = Project::createNew("Episode");
    snapshot->setShow("Legacy edit");
    ASSERT_TRUE(ProjectSerializer{}.saveNew(*snapshot, legacy));
    ASSERT_TRUE(std::filesystem::copy_file(legacy, shared / "Episode 2 2025-01-02 at 10.11.12.rtp"));

    auto settings = appSettings();
    settings.remove("Recovery/identity");
    settings.setValue("LastProjectPath", QFileInfo(owner).absoluteFilePath());
    RecoveryDialogs dialogs;
    ProjectRecoveryTestAccess::restart(controller);
    EXPECT_TRUE(dialogs.messages.empty());
    dialogs.chosenFile = QFileInfo(legacy).absoluteFilePath();
    controller.onRestoreFromAutoSave();
    EXPECT_EQ(dialogs.rows, 1);
    ASSERT_EQ(dialogs.messages.size(), 1);
    EXPECT_TRUE(dialogs.messages.first().contains("legacy copy"));
    ASSERT_TRUE(mw.currentProject());
    EXPECT_EQ(mw.currentProject()->show(), "Legacy edit");
    EXPECT_TRUE(mw.currentProject()->isModified());
    EXPECT_TRUE(mw.currentProject()->filePath().empty());
    ProjectController::SaveServices services;
    services.choosePath = [] { return QString{}; };
    controller.setSaveServices(std::move(services));
    EXPECT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Cancelled);
    auto original = ProjectSerializer{}.load(owner);
    ASSERT_TRUE(original);
    EXPECT_TRUE(original->show().empty());
    EXPECT_TRUE(std::filesystem::exists(legacy));
}

TEST_F(MainWindowTest, RecoverySameNameUntitledSessionsRemainSeparateAfterDeclining)
{
    const auto root = projects.filePath("Unsaved");
    QStringList files;
    for (const char* show : {"First", "Other"}) {
        MainWindow mw;
        auto& controller = mw.projectController();
        ProjectRecoveryTestAccess::configure(controller, root);
        controller.setCurrentProject(Project::createNew("Untitled"));
        mw.currentProject()->setShow(show);
        mw.currentProject()->setModified(true);
        controller.onAutoSave();
        ASSERT_TRUE(waitForRecovery(controller));
        files << appSettings().value("Recovery/verifiedFile").toString();
        ASSERT_TRUE(QFileInfo::exists(files.last()));
    }
    ASSERT_NE(QFileInfo(files.front()).absolutePath(), QFileInfo(files.back()).absolutePath());

    MainWindow restarted;
    auto& controller = restarted.projectController();
    ProjectRecoveryTestAccess::configure(controller, root);
    RecoveryDialogs dialogs;
    dialogs.accept = false;
    ProjectRecoveryTestAccess::restart(controller);
    ASSERT_EQ(dialogs.messages.size(), 1);
    EXPECT_FALSE(restarted.currentProject());
    dialogs.accept = true;
    dialogs.chosenFile = files.front();
    controller.onRestoreFromAutoSave();
    EXPECT_EQ(dialogs.rows, 2);
    ASSERT_TRUE(restarted.currentProject());
    EXPECT_EQ(restarted.currentProject()->show(), "First");
    EXPECT_TRUE(restarted.currentProject()->filePath().empty());
    EXPECT_TRUE(restarted.currentProject()->isModified());
    EXPECT_TRUE(QFileInfo::exists(files.last()));
}

TEST_F(MainWindowTest, RecoveryPickerUsesSelectedPathForIdenticalTimesAndSizes)
{
    MainWindow mw;
    auto& controller = mw.projectController();
    const auto owner = QFileInfo(projects.filePath("Owner.rtp")).filesystemFilePath();
    auto project = Project::createNew("Owner");
    project->setFilePath(owner);
    controller.setCurrentProject(std::move(project));
    ASSERT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Saved);
    const auto folder = AutoSave::autoSaveFolder(owner);
    ASSERT_FALSE(folder.empty());
    ASSERT_TRUE(std::filesystem::create_directories(folder));
    auto copy = Project::createNew("Owner");
    const auto stamp = std::filesystem::file_time_type::clock::now();
    for (const char* show : {"First", "Other"}) {
        copy->setShow(show);
        const auto file = AutoSave::makeTimestampedPath(folder, "Owner");
        ASSERT_TRUE(ProjectSerializer{}.saveNew(*copy, file));
        std::filesystem::last_write_time(file, stamp);
    }
    const auto entries = AutoSave::listAutoSaves(owner);
    ASSERT_EQ(entries.size(), 2u);
    ASSERT_EQ(entries[0].time, entries[1].time);
    ASSERT_EQ(entries[0].size, entries[1].size);
    RecoveryDialogs dialogs;
    dialogs.chosenFile = QFileInfo(entries[1].path).absoluteFilePath();
    controller.onRestoreFromAutoSave();
    EXPECT_EQ(dialogs.rows, 2);
    ASSERT_TRUE(mw.currentProject());
    EXPECT_EQ(mw.currentProject()->show(), "First");
    EXPECT_TRUE(mw.currentProject()->isModified());
    EXPECT_EQ(mw.currentProject()->filePath(), owner);
}

TEST_F(MainWindowTest, RecoveryBlockedFolderDoesNotOverwriteLastGoodBookmark)
{
    MainWindow mw;
    auto& controller = mw.projectController();
    auto project = Project::createNew("ReadOnly");
    const auto owner = QFileInfo(projects.filePath("ReadOnly.rtp")).filesystemFilePath();
    project->setFilePath(owner);
    controller.setCurrentProject(std::move(project));
    ASSERT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Saved);
    const auto folder = AutoSave::autoSaveFolder(owner);
    ASSERT_FALSE(folder.empty());
    QFile blocker(folder.parent_path());
    ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
    blocker.close();
    appSettings().setValue("Recovery/verifiedFile", "previous.rtp");
    mw.currentProject()->setModified(true);
    controller.onAutoSave();
    ASSERT_TRUE(waitForRecovery(controller));
    EXPECT_EQ(appSettings().value("Recovery/verifiedFile").toString(), "previous.rtp");
    EXPECT_TRUE(mw.currentProject()->isModified());
    EXPECT_TRUE(mw.statusBar()->currentMessage().contains("Auto-save failed"));
    ASSERT_TRUE(blocker.remove());
    controller.onAutoSave();
    ASSERT_TRUE(waitForRecovery(controller));
    EXPECT_EQ(AutoSave::listAutoSaves(owner).size(), 1u);
    EXPECT_TRUE(mw.currentProject()->isModified());
    EXPECT_NE(appSettings().value("Recovery/verifiedFile").toString(), "previous.rtp");
}

TEST_F(MainWindowTest, ConstructDefault)
{
    MainWindow mw;
    // Version-agnostic: the title embeds ROUNDTABLE_VERSION, which bumps
    // per release (a hardcoded "v2.0" rotted when the version moved on).
    EXPECT_TRUE(mw.windowTitle().startsWith("ROUNDTABLE NLE"));
    EXPECT_GE(mw.minimumWidth(), 1280);
    EXPECT_GE(mw.minimumHeight(), 720);
}

TEST_F(MainWindowTest, NoPanelsBeforeBuild)
{
    MainWindow mw;
    EXPECT_EQ(mw.timelinePanel(), nullptr);
    EXPECT_EQ(mw.projectBin(), nullptr);
    EXPECT_EQ(mw.dockCount(), 0);
}

TEST_F(MainWindowTest, ExportQueueHasResizableVerticalPane)
{
    ExportPanel panel;

    auto* splitter = panel.queueSplitter();
    ASSERT_NE(splitter, nullptr);
    ASSERT_NE(panel.jobList(), nullptr);
    EXPECT_EQ(splitter->orientation(), Qt::Vertical);
    EXPECT_EQ(splitter->count(), 2);
    EXPECT_EQ(splitter->widget(1), panel.jobList());
    EXPECT_FALSE(splitter->childrenCollapsible());
    EXPECT_FALSE(splitter->isCollapsible(1));
    EXPECT_EQ(panel.jobList()->maximumHeight(), QWIDGETSIZE_MAX);
    EXPECT_EQ(panel.jobList()->sizePolicy().verticalPolicy(), QSizePolicy::Expanding);
}

TEST_F(MainWindowTest, ExportQueueRowsReserveSpaceForCompletedControls)
{
    const rt::test::KeepSetting folder(QStringLiteral("export/lastOutputDir"));   // queueing saves it
    ExportPanel panel;
    auto project = Project::createNew("Queue Row Layout");
    ASSERT_NE(project, nullptr);
    panel.setProject(project.get());
    panel.setTimeline(project->timeline());
    panel.setExportFrameCallback([](
        const std::shared_ptr<const ExportRenderSnapshot>&,
        int64_t, uint32_t, uint32_t, bool, bool) -> std::shared_ptr<CachedFrame> {
            return {};
        });

    for (int i = 0; i < 3; ++i) {
        panel.outputPath()->setText(
            QDir::temp().filePath(QStringLiteral("queue_row_%1.mp4").arg(i)));
        ASSERT_TRUE(QMetaObject::invokeMethod(
            &panel, "onAddToQueue", Qt::DirectConnection));
    }

    panel.resize(1200, 900);
    panel.show();
    QApplication::processEvents();

    ASSERT_EQ(panel.jobList()->count(), 3);
    int previousBottom = -1;
    for (int i = 0; i < panel.jobList()->count(); ++i) {
        auto* item = panel.jobList()->item(i);
        auto* rowWidget = panel.jobList()->itemWidget(item);
        ASSERT_NE(item, nullptr);
        ASSERT_NE(rowWidget, nullptr);

        auto* reveal = rowWidget->findChild<QPushButton*>(QStringLiteral("JobReveal"));
        ASSERT_NE(reveal, nullptr);
        reveal->show(); // Simulate the control appearing when the job is Done.
        QApplication::processEvents();

        const QRect rect = panel.jobList()->visualItemRect(item);
        EXPECT_GT(rect.top(), previousBottom);
        EXPECT_GE(item->sizeHint().height(), rowWidget->minimumHeight());
        EXPECT_GE(item->sizeHint().height(),
                  Theme::metrics().controlHeightSm + 2 * Theme::metrics().spacingSm);
        previousBottom = rect.bottom();
    }
}

TEST_F(MainWindowTest, ExportExecutorMarshalsAndPipelinesFrames)
{
    ExportRenderExecutor executor;
    executor.beginRun();
    const auto snapshot = std::make_shared<ExportRenderSnapshot>();

    auto pumpUntilReady = [](auto& future) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(2);
        while (future.wait_for(std::chrono::milliseconds(0)) !=
                   std::future_status::ready &&
               std::chrono::steady_clock::now() < deadline) {
            QApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return future.wait_for(std::chrono::milliseconds(0)) ==
               std::future_status::ready;
    };

    bool preflightOnRenderThread = false;
    auto preflightFuture = std::async(std::launch::async, [&] {
        return executor.preflight(snapshot,
            [&](const std::shared_ptr<const ExportRenderSnapshot>&) {
                preflightOnRenderThread =
                    QThread::currentThread() == executor.executionThread();
                RenderPreflightResult result;
                result.status = RenderResultStatus::Ready;
                return result;
            });
    });
    ASSERT_TRUE(pumpUntilReady(preflightFuture));
    EXPECT_EQ(preflightFuture.get().status, RenderResultStatus::Ready);
    EXPECT_TRUE(preflightOnRenderThread);
    EXPECT_NE(executor.executionThread(), QApplication::instance()->thread());

    std::vector<int64_t> renderedTicks;
    const ExportRenderExecutor::RenderCallback renderCallback =
        [&](const std::shared_ptr<const ExportRenderSnapshot>&,
            int64_t tick, uint32_t width, uint32_t height,
            bool, bool preserveAlpha) {
            EXPECT_EQ(QThread::currentThread(), executor.executionThread());
            renderedTicks.push_back(tick);
            RenderResult result;
            result.timelineTick = tick;
            result.status = RenderResultStatus::Ready;
            result.diagnostics.status = result.status;
            result.frame = std::make_shared<CachedFrame>();
            result.frame->width = width;
            result.frame->height = height;
            result.frame->stride = width * 4;
            result.frame->pixels.resize(
                static_cast<size_t>(result.frame->stride) * height, 0x7f);
            result.frame->preservesAlpha = preserveAlpha;
            return result;
        };

    auto firstFuture = std::async(std::launch::async, [&] {
        return executor.render(snapshot, 0, 1600, 2, 2,
                               true, true, renderCallback);
    });
    ASSERT_TRUE(pumpUntilReady(firstFuture));
    const auto first = firstFuture.get();
    ASSERT_EQ(first.status, RenderResultStatus::Ready);
    ASSERT_NE(first.frame, nullptr);
    EXPECT_EQ(first.timelineTick, 0);
    EXPECT_TRUE(first.frame->preservesAlpha);

    auto secondFuture = std::async(std::launch::async, [&] {
        return executor.render(snapshot, 1600, -1, 2, 2,
                               true, true, renderCallback);
    });
    ASSERT_TRUE(pumpUntilReady(secondFuture));
    const auto second = secondFuture.get();
    ASSERT_EQ(second.status, RenderResultStatus::Ready);
    ASSERT_NE(second.frame, nullptr);
    EXPECT_EQ(second.timelineTick, 1600);
    EXPECT_TRUE(second.frame->preservesAlpha);
    EXPECT_EQ(renderedTicks, (std::vector<int64_t>{0, 1600}));

    bool storedOnRenderThread = false;
    EXPECT_TRUE(executor.storeFrame(
        snapshot, 1600, second.frame,
        [&](const std::shared_ptr<const ExportRenderSnapshot>&,
            int64_t storedTick, const std::shared_ptr<CachedFrame>& stored) {
            storedOnRenderThread =
                QThread::currentThread() == executor.executionThread();
            EXPECT_EQ(storedTick, 1600);
            EXPECT_EQ(stored, second.frame);
        }));
    EXPECT_TRUE(storedOnRenderThread);

    executor.discardPendingWork();

    // A completed/canceled executor must be reusable for the next queued run.
    executor.beginRun();
    auto repeatedRun = std::async(std::launch::async, [&] {
        return executor.render(snapshot, 0, -1, 2, 2,
                               true, true, renderCallback);
    });
    ASSERT_TRUE(pumpUntilReady(repeatedRun));
    EXPECT_EQ(repeatedRun.get().status, RenderResultStatus::Ready);
    EXPECT_EQ(renderedTicks, (std::vector<int64_t>{0, 1600, 0}));
    executor.discardPendingWork();
}

TEST_F(MainWindowTest, ExportExecutorStartsNextCompositeBeforeNextWorkerCall)
{
    ExportRenderExecutor executor;
    executor.beginRun();
    const auto snapshot = std::make_shared<ExportRenderSnapshot>();

    std::mutex mutex;
    std::condition_variable cv;
    bool secondEntered = false;
    bool releaseSecond = false;

    const ExportRenderExecutor::RenderCallback renderCallback =
        [&](const std::shared_ptr<const ExportRenderSnapshot>&,
            int64_t tick, uint32_t width, uint32_t height, bool, bool) {
            if (tick == 1600) {
                std::unique_lock lock(mutex);
                secondEntered = true;
                cv.notify_all();
                cv.wait_for(lock, std::chrono::seconds(2),
                            [&] { return releaseSecond; });
            }
            RenderResult result;
            result.timelineTick = tick;
            result.status = RenderResultStatus::Ready;
            result.diagnostics.status = result.status;
            result.frame = std::make_shared<CachedFrame>();
            result.frame->width = width;
            result.frame->height = height;
            result.frame->stride = width * 4;
            result.frame->pixels.resize(
                static_cast<size_t>(result.frame->stride) * height);
            return result;
        };

    auto first = std::async(std::launch::async, [&] {
        return executor.render(snapshot, 0, 1600, 2, 2,
                               true, false, renderCallback);
    });
    ASSERT_EQ(first.wait_for(std::chrono::seconds(2)),
              std::future_status::ready);
    EXPECT_EQ(first.get().timelineTick, 0);

    bool enteredBeforeSecondCall = false;
    {
        std::unique_lock lock(mutex);
        enteredBeforeSecondCall = cv.wait_for(
            lock, std::chrono::seconds(2), [&] { return secondEntered; });
        releaseSecond = true;
    }
    cv.notify_all();
    EXPECT_TRUE(enteredBeforeSecondCall)
        << "frame N+1 was not pre-submitted while frame N was available to encode";

    auto second = std::async(std::launch::async, [&] {
        return executor.render(snapshot, 1600, -1, 2, 2,
                               true, false, renderCallback);
    });
    ASSERT_EQ(second.wait_for(std::chrono::seconds(2)),
              std::future_status::ready);
    EXPECT_EQ(second.get().timelineTick, 1600);

    executor.discardPendingWork();
}

TEST_F(MainWindowTest, ExportExecutorStopCancelsPendingRenderDispatch)
{
    ExportRenderExecutor executor;
    executor.beginRun();
    const auto snapshot = std::make_shared<ExportRenderSnapshot>();
    std::atomic<bool> releaseBlocker{false};
    std::promise<void> blockerEnteredPromise;
    auto blockerEntered = blockerEnteredPromise.get_future();

    auto activeRender = std::async(std::launch::async, [&] {
        return executor.render(
            snapshot, 0, -1, 2, 2, true, false,
            [&](const std::shared_ptr<const ExportRenderSnapshot>&,
                int64_t tick, uint32_t width, uint32_t height, bool, bool) {
                blockerEnteredPromise.set_value();
                const auto deadline = std::chrono::steady_clock::now() +
                                      std::chrono::seconds(2);
                while (!releaseBlocker.load(std::memory_order_acquire) &&
                       std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                RenderResult result;
                result.timelineTick = tick;
                result.status = RenderResultStatus::Ready;
                result.diagnostics.status = result.status;
                result.frame = std::make_shared<CachedFrame>();
                result.frame->width = width;
                result.frame->height = height;
                result.frame->stride = width * 4;
                result.frame->pixels.resize(
                    static_cast<size_t>(result.frame->stride) * height);
                return result;
            });
    });

    if (blockerEntered.wait_for(std::chrono::seconds(1)) !=
        std::future_status::ready) {
        releaseBlocker.store(true, std::memory_order_release);
        executor.requestStop();
        executor.discardPendingWork();
        FAIL() << "render-thread blocker did not start";
    }

    int callbackCalls = 0;

    auto pending = std::async(std::launch::async, [&] {
        return executor.preflight(snapshot,
            [&](const std::shared_ptr<const ExportRenderSnapshot>&) {
                ++callbackCalls;
                RenderPreflightResult result;
                result.status = RenderResultStatus::Ready;
                return result;
            });
    });

    // The render thread is occupied, so this preflight remains queued while
    // its queue worker waits. Cancellation must wake both waiting callers
    // without requiring the queued callbacks to execute.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    executor.requestStop();
    ASSERT_EQ(pending.wait_for(std::chrono::milliseconds(500)),
              std::future_status::ready);
    EXPECT_EQ(pending.get().status, RenderResultStatus::Canceled);
    ASSERT_EQ(activeRender.wait_for(std::chrono::milliseconds(500)),
              std::future_status::ready);
    EXPECT_EQ(activeRender.get().status, RenderResultStatus::Canceled);
    releaseBlocker.store(true, std::memory_order_release);
    executor.discardPendingWork();
    EXPECT_EQ(callbackCalls, 0);
}

TEST_F(MainWindowTest, ExportExecutorOwnsProductionSessionUntilThreadJoin)
{
    auto project = std::shared_ptr<Project>(
        Project::createNew("Thread-owned export session").release());
    ASSERT_NE(project, nullptr);
    auto snapshot = std::make_shared<ExportRenderSnapshot>();
    snapshot->project = project;
    snapshot->timeline = std::shared_ptr<const Timeline>(
        project, project->sequence(0));
    snapshot->editVersion = 1;
    snapshot->rangeStartTick = 0;
    snapshot->rangeEndTick = 1600;

    auto session = std::make_shared<ExportRenderSession>(
        ExportRenderSession::Dependencies{});
    std::weak_ptr<ExportRenderSession> weakSession = session;

    ExportRenderExecutor executor;
    executor.beginRun(session);
    session.reset();

    auto preflight = std::async(std::launch::async, [&] {
        return executor.preflight(snapshot, {});
    });
    ASSERT_EQ(preflight.wait_for(std::chrono::seconds(2)),
              std::future_status::ready);
    EXPECT_EQ(preflight.get().status, RenderResultStatus::Ready);

    auto render = std::async(std::launch::async, [&] {
        return executor.render(snapshot, 0, -1, 2, 2,
                               true, false, {});
    });
    ASSERT_EQ(render.wait_for(std::chrono::seconds(2)),
              std::future_status::ready);
    const auto result = render.get();
    ASSERT_TRUE(result.isComplete());
    ASSERT_NE(result.frame, nullptr);
    EXPECT_TRUE(executor.storeFrame(snapshot, 0, result.frame, {}));

    EXPECT_FALSE(weakSession.expired());
    executor.discardPendingWork();
    EXPECT_TRUE(weakSession.expired());
}

TEST_F(MainWindowTest, BuildPanelsCreatesAllPanels)
{
    MainWindow mw;
    Timeline tl;
    CommandStack cs;

    mw.setTimeline(&tl);
    mw.setCommandStack(&cs);
    mw.buildPanels();

    EXPECT_NE(mw.timelinePanel(), nullptr);
    EXPECT_NE(mw.sourceMonitor(), nullptr);
    EXPECT_NE(mw.programMonitor(), nullptr);
    EXPECT_NE(mw.projectBin(), nullptr);
    EXPECT_NE(mw.propertiesPanel(), nullptr);
    EXPECT_NE(mw.effectsPanel(), nullptr);
}

TEST_F(MainWindowTest, BuildPanelsIdempotent)
{
    MainWindow mw;
    mw.buildPanels();
    int count = mw.dockCount();
    mw.buildPanels(); // Should not create duplicates
    EXPECT_EQ(mw.dockCount(), count);
}

TEST_F(MainWindowTest, GraphicsLayerSelectionFollowsActiveTimeline)
{
    Timeline first;
    Timeline second;
    auto* track = second.addVideoTrack("Text");
    auto owned = std::make_unique<GraphicClip>();
    owned->setDuration(48000);
    auto* bottom = owned->addTextLayer("Bottom text");
    auto* top = owned->addTextLayer("Top text");
    auto* clip = track->addClip(std::move(owned));

    TimelineWorkspace workspace;
    workspace.setTimeline(&first);
    workspace.buildPanels();
    workspace.setTimeline(&second);
    auto* graphics = workspace.graphicsEditorPanel();
    ASSERT_NE(graphics, nullptr);
    graphics->setClip(clip, track);
    graphics->selectLayerByStackIndex(0);
    EXPECT_EQ(graphics->selectedLayer(), bottom);
    graphics->selectLayerByStackIndex(1);
    EXPECT_EQ(graphics->selectedLayer(), top);

    // Closing a project must also discard the old clip/layer binding.
    workspace.setTimeline(nullptr);
    EXPECT_EQ(graphics->selectedLayer(), nullptr);
}

TEST_F(MainWindowTest, SequenceHistoryRebindsActiveTimelineTabsAndSourceMonitor)
{
    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    auto project = Project::createNew("Sequence controls");
    auto* previous = project->addSequence("B");
    auto* child = project->addSequence("C");
    project->addSequence("D");
    project->setOpenSequenceIndices({1, 2});
    project->setActiveSequence(1);
    ASSERT_TRUE(mw.projectController().setCurrentProject(std::move(project)));
    auto* bin = mw.projectBin();
    auto* workspace = mw.timelineWorkspace();
    auto* monitor = workspace->sourceMonitor();
    auto* tree = bin->findChild<MediaDragTreeWidget*>();
    auto* tabs = workspace->findChild<QTabBar*>(QStringLiteral("SequenceTabBar"));
    ASSERT_TRUE(tree && tabs && monitor);
    monitor->sequenceDropReceived(2);
    ASSERT_TRUE(monitor->isSequenceLoaded());
    ASSERT_EQ(monitor->sequenceIndex(), 2u);
    bin->refreshSequences();
    for (QTreeWidgetItemIterator item(tree); *item; ++item) {
        if (!(*item)->data(0, Qt::UserRole + 3).toBool() ||
            (*item)->data(0, Qt::UserRole + 4).toULongLong() != 1) continue;
        tree->clearSelection();
        tree->setCurrentItem(*item);
        break;
    }
    QTest::keyClick(tree, Qt::Key_Delete);
    ASSERT_EQ(mw.currentProject()->sequenceCount(), 3u);
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(mw.timeline(), child);
        EXPECT_EQ(workspace->timeline(), child);
        EXPECT_EQ(monitor->sequenceIndex(), 1u);
        ASSERT_EQ(tabs->count(), 1);
        EXPECT_EQ(tabs->tabText(0), "C");
        EXPECT_EQ(mw.currentProject()->openSequenceIndices(), (std::vector<size_t>{1}));
        ASSERT_TRUE(commands.undo());
        ASSERT_EQ(mw.timeline(), previous);
        EXPECT_EQ(workspace->timeline(), previous);
        EXPECT_EQ(monitor->sequenceIndex(), 2u);
        ASSERT_EQ(tabs->count(), 2);
        EXPECT_EQ(tabs->tabText(tabs->currentIndex()), "B");
        ASSERT_TRUE(commands.redo());
    }
    workspace->sequenceTabDuplicateRequested(1);
    ASSERT_EQ(mw.currentProject()->sequenceCount(), 4u);
    const auto id = mw.currentProject()->sequence(3)->id();
    ASSERT_TRUE(commands.undo());
    ASSERT_EQ(mw.currentProject()->sequenceCount(), 3u);
    ASSERT_TRUE(commands.redo());
    ASSERT_EQ(mw.currentProject()->sequenceCount(), 4u);
    EXPECT_EQ(mw.currentProject()->sequence(3)->id(), id);
}

TEST_F(MainWindowTest, ClosingSequenceTabImmediatelyUpdatesSavedProjectState)
{
    auto project = Project::createNew("Sequence Tab State");
    project->addSequence("Sequence 2");
    project->addSequence("Sequence 3");
    project->setOpenSequenceIndices({0, 1, 2});

    TimelineWorkspace workspace;
    workspace.buildPanels();
    workspace.setProject(project.get());

    auto* tabs = workspace.findChild<QTabBar*>(QStringLiteral("SequenceTabBar"));
    ASSERT_NE(tabs, nullptr);
    ASSERT_EQ(tabs->count(), 3);

    tabs->tabCloseRequested(1);

    EXPECT_EQ(tabs->count(), 2);
    EXPECT_EQ(project->openSequenceIndices(), (std::vector<size_t>{0, 2}));

    ProjectSerializer serializer;
    auto loaded = serializer.deserialize(serializer.serialize(*project));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->openSequenceIndices(), (std::vector<size_t>{0, 2}));
}

TEST_F(MainWindowTest, DockCount)
{
    MainWindow mw;
    mw.buildPanels();
    // 16 dock widgets in the dockable layout. Update this count when a
    // dock panel is added/removed — it catches accidentally dropped docks.
    EXPECT_EQ(mw.dockCount(), 16);
}

// ═════════════════════════════════════════════════════════════════════════════
// Dock widget management
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(MainWindowTest, DockForPanelFound)
{
    MainWindow mw;
    mw.buildPanels();

    // Dockable layout: dockForPanel returns the QDockWidget for named panels
    EXPECT_NE(mw.dockForPanel("Project Bin"), nullptr);
    EXPECT_NE(mw.dockForPanel("Source Monitor"), nullptr);
    EXPECT_NE(mw.dockForPanel("Program Monitor"), nullptr);
    EXPECT_NE(mw.dockForPanel("Effect Controls"), nullptr);
    EXPECT_NE(mw.timelinePanel(), nullptr);
    EXPECT_NE(mw.propertiesPanel(), nullptr);
    EXPECT_NE(mw.projectBin(), nullptr);
}

TEST_F(MainWindowTest, DockForPanelNotFound)
{
    MainWindow mw;
    mw.buildPanels();
    EXPECT_EQ(mw.dockForPanel("Nonexistent"), nullptr);
}

TEST_F(MainWindowTest, DockContainsPanelWidget)
{
    MainWindow mw;
    mw.buildPanels();

    // Dock widgets contain the actual panel widgets
    auto* dock = mw.dockForPanel("Project Bin");
    ASSERT_NE(dock, nullptr);
    EXPECT_EQ(dock->widget(), mw.projectBin());

    auto* dockProps = mw.dockForPanel("Effect Controls");
    ASSERT_NE(dockProps, nullptr);
    EXPECT_EQ(dockProps->widget(), qobject_cast<QWidget*>(mw.effectControlsPanel()));
}

TEST_F(MainWindowTest, PanelsAccessible)
{
    MainWindow mw;
    mw.buildPanels();

    // All panels should be accessible
    EXPECT_NE(mw.sourceMonitor(), nullptr);
    EXPECT_NE(mw.programMonitor(), nullptr);
    EXPECT_NE(mw.effectsPanel(), nullptr);
    EXPECT_NE(mw.historyPanel(), nullptr);
}

// ═════════════════════════════════════════════════════════════════════════════
// Menu bar
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(MainWindowTest, MenuBarCreated)
{
    MainWindow mw;
    mw.buildPanels();
    mw.buildMenuBar();

    auto* mb = mw.menuBar();
    EXPECT_NE(mb, nullptr);

    auto actions = mb->actions();
    EXPECT_GE(actions.size(), 5); // File, Edit, View, Timeline, Audio, Help
}

TEST_F(MainWindowTest, MenuBarHasFileMenu)
{
    MainWindow mw;
    mw.buildMenuBar();

    auto menus = mw.menuBar()->actions();
    bool found = false;
    for (auto* a : menus) {
        if (a->text().contains("File")) { found = true; break; }
    }
    EXPECT_TRUE(found) << "File menu not found";
}

TEST_F(MainWindowTest, MenuBarHasEditMenu)
{
    MainWindow mw;
    mw.buildMenuBar();

    auto menus = mw.menuBar()->actions();
    bool found = false;
    for (auto* a : menus) {
        if (a->text().contains("Edit")) { found = true; break; }
    }
    EXPECT_TRUE(found) << "Edit menu not found";
}

// ═════════════════════════════════════════════════════════════════════════════
// Workspace
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(MainWindowTest, FullScreenToggle)
{
    MainWindow mw;
    EXPECT_FALSE(mw.isFullScreenPreview());
}

// Exercise the same dynamically populated menu used by the editor. Always
// reacquire its actions after a rebuild, since Window clears the submenu.
QMenu* workspacesMenu(MainWindow& mw)
{
    for (auto* action : mw.menuBar()->actions()) {
        auto* window = action->menu();
        if (!window || window->title().remove('&') != "Window") continue;
        if (!QMetaObject::invokeMethod(window, "aboutToShow", Qt::DirectConnection))
            return nullptr;
        for (auto* entry : window->actions())
            if (entry->menu() && entry->menu()->title() == "Workspaces")
                return entry->menu();
    }
    return nullptr;
}

QAction* workspaceAction(MainWindow& mw, const QString& name)
{
    auto* menu = workspacesMenu(mw);
    if (!menu) return nullptr;
    for (auto* action : menu->actions())
        if (action->text() == name) return action;
    return nullptr;
}

// Optionally supply real frames from the offline review scene. Feed the
// existing native viewports so the capture exercises their true fit and
// layout. The tests do not require media files, a browser or GPU playback.
static std::shared_ptr<CachedFrame> reviewFrame(const QString& path)
{
    const auto image = QImage(path).convertToFormat(QImage::Format_ARGB32);
    if (image.isNull()) return {};
    auto frame = std::make_shared<CachedFrame>();
    frame->width = image.width();
    frame->height = image.height();
    frame->stride = image.bytesPerLine();
    frame->pixels.assign(image.constBits(), image.constBits() + image.sizeInBytes());
    return frame;
}

TEST_F(MainWindowTest, DualMonitorsKeepsPagesAndRestoresPreviousWorkspace)
{
    // Some panels construct style strings before the application preset is applied.
    (void)WorkspaceTheme::colors(true);
    Theme::apply();
    const auto applicationStyle = qApp->styleSheet();
    const auto applicationPalette = qApp->palette();
    const auto clipVideo = Theme::colors().clipVideo;
    Timeline sequence;
    sequence.setName("North Light");
    sequence.settings().setFrameRate(24);
    TimelineWaveformCache waveforms;
    constexpr int64_t second = 48000;
    auto* grade = sequence.addVideoTrack("V3");
    auto* titles = sequence.addVideoTrack("V2");
    auto* video = sequence.addVideoTrack("V1");
    auto* speech = sequence.addAudioTrack("A1");
    auto* music = sequence.addAudioTrack("A2");
    auto* ambient = sequence.addAudioTrack("A3");
    for (auto* track : {grade, titles, video, speech, music, ambient})
        track->setHeight(track == video || track == speech ? 49 : 38);
    auto picture = [](Track* track, int start, int length, const char* label) {
        auto clip = std::make_unique<VideoClip>();
        clip->setLabel(label);
        clip->setTimelineIn(start * 48000LL);
        clip->setDuration(length * 48000LL);
        return track->addClip(std::move(clip));
    };
    picture(grade, 6, 20, "Adjustment Layer - Color grade")->setColor(0xffdc80da);
    picture(titles, 1, 4, "Field Notes")->setColor(0xff47b8f6);
    picture(titles, 11, 8, "North Light")->setColor(0xff47b8f6);
    picture(titles, 24, 6, "End credits")->setColor(0xff47b8f6);
    picture(video, 0, 6, "Coastal ridge.mov");
    picture(video, 6, 5, "Shoreline.mov");
    auto* selected = picture(video, 11, 8, "Beacon.mov");
    picture(video, 19, 5, "Breakwater.mov");
    picture(video, 24, 8, "Afterglow.mov");
    auto sound = [&waveforms](Track* track, int start, int length, const char* name) {
        auto clip = std::make_unique<AudioClip>();
        clip->setLabel(name);
        clip->setTimelineIn(start * 48000LL);
        clip->setDuration(length * 48000LL);
        const auto id = track->addClip(std::move(clip))->id();
        // Deterministic test peaks at the native 480-sample interval.
        std::vector<float> peaks(length * 100);
        uint32_t seed = 317 + start + length;
        for (size_t i = 0; i < peaks.size(); ++i) {
            seed = seed * 1664525u + 1013904223u;
            const float amplitude = static_cast<float>(seed >> 16) / 65535.0f;
            peaks[i] = amplitude * (0.6f + 0.38f * std::sin(i * 0.16f + start));
        }
        waveforms[id] = std::make_shared<TimelineWaveform>(std::move(peaks));
    };
    sound(speech, 0, 6, "Narration");
    sound(speech, 7, 4, "Take 2");
    sound(speech, 11, 7, "Take 3");
    sound(speech, 19, 6, "Take 4");
    sound(speech, 26, 6, "Take 5");
    sound(music, 0, 13, "Surf.wav");
    sound(music, 13, 13, "Breakwater.wav");
    sound(music, 26, 6, "Surf.wav");
    sound(ambient, 0, 32, "Undertow.wav");
    sequence.setPlayheadPosition(14 * second + second / 2);
    PlaybackController playback;
    playback.setTimeline(&sequence);
    playback.setFrameRate(24);
    MainWindow mw;
    mw.setPlaybackController(&playback);
    mw.setTimeline(&sequence);
    mw.setAttribute(Qt::WA_DontShowOnScreen);
    mw.buildPanels();
    mw.buildMenuBar();
    mw.resize(1600, 900);
    mw.setCurrentPage(Page::Timeline);
    mw.show();
    QTest::qWait(80);

    auto* timeline = mw.timelineWorkspace();
    auto* rail = mw.findChild<NavRail*>();
    ASSERT_NE(rail, nullptr);
    ASSERT_NE(timeline, nullptr);
    auto* source = mw.dockForPanel("Source Monitor");
    auto* program = mw.dockForPanel("Program Monitor");
    auto* bin = mw.dockForPanel("Project Bin");
    auto* effects = mw.dockForPanel("Effect Controls");
    auto* meters = mw.dockForPanel("Audio Meters");
    ASSERT_TRUE(source && program && bin && effects && meters);
    mw.effectControlsPanel()->setClip(selected, video);
    ASSERT_EQ(mw.effectControlsPanel()->clip(), selected);
    const auto count = mw.dockCount();
    const auto priorStyle = timeline->styleSheet();
    const auto originalWidth = rail->width();
    const int originalInspectorMinimum = effects->minimumWidth();
    // Tab groups use one shared tab bar and collapse the individual title bars.
    ASSERT_NE(program->titleBarWidget(), nullptr);
    const auto originalProgramTitleHeight = program->titleBarWidget()->sizeHint().height();
    auto* ruler = mw.programMonitor()->miniTimeline();
    ASSERT_NE(ruler, nullptr);
    EXPECT_EQ(ruler->height(), UiScale::px(MiniTimeline::kBarHeight));
    auto* voice = mw.dockForPanel("Voice Generator");
    auto* voiceForm = voice ? voice->widget() : nullptr;
    auto* search = mw.projectBin()->searchField();
    const auto searchStyle = search->styleSheet();
    const auto menuStyle = mw.menuBar()->styleSheet();
    mw.timelinePanel()->setFrameRate(24);
    mw.timelinePanel()->layoutEngine().setPixelsPerSecond(27.0);
    mw.timelinePanel()->notifyZoomChanged();
    mw.timelinePanel()->setPlayheadPosition(sequence.playheadPosition());
    ASSERT_FALSE(mw.dualMonitorWorkspaceActive());
    ASSERT_FALSE(WorkspaceTheme::enabled(timeline));
    meters->hide();
    mw.saveWorkspace("last_session");
    const auto priorState = appSettings().value("workspace/last_session/dockState").toByteArray();
    ASSERT_FALSE(priorState.isEmpty());
    appSettings().setValue("WorkspacePresets/USE_AS_DEFAULT/dockState", priorState);

    auto* action = workspaceAction(mw, "Dual Monitors");
    ASSERT_NE(action, nullptr);
    EXPECT_FALSE(action->isChecked());
    EXPECT_TRUE(action->shortcut().isEmpty());
    action->trigger();
    QTest::qWait(120);
    ASSERT_TRUE(mw.dualMonitorWorkspaceActive());
    EXPECT_EQ(mw.currentPage(), Page::Timeline);
    EXPECT_EQ(mw.dockCount(), count);
    EXPECT_TRUE(WorkspaceTheme::enabled(timeline));
    EXPECT_TRUE(WorkspaceTheme::enabled(source));
    EXPECT_FALSE(WorkspaceTheme::enabled(mw.projectPanel()));
    EXPECT_EQ(qApp->styleSheet(), applicationStyle);
    EXPECT_TRUE(qApp->palette() == applicationPalette);
    EXPECT_EQ(Theme::colors().clipVideo, clipVideo);
    EXPECT_EQ(mw.effectControlsPanel()->clip(), selected);
    EXPECT_EQ(Theme::metrics().panelHeaderHeight, 28);
    EXPECT_EQ(Theme::typography().sizeBody, 13);
    auto checkMonitorTitles = [&] {
        for (auto* dock : {source, program}) {
            SCOPED_TRACE(dock->windowTitle().toStdString());
            auto* title = dock->titleBarWidget();
            ASSERT_NE(title, nullptr);
            EXPECT_TRUE(title->isVisible());
            EXPECT_EQ(title->height(), 25);
            const auto* text = title->findChild<QLabel*>();
            ASSERT_NE(text, nullptr);
            EXPECT_EQ(text->font().pixelSize(), 12);
            EXPECT_FALSE(text->font().bold());
            EXPECT_GT(dock->widget()->y(), title->geometry().bottom());
        }
    };
    checkMonitorTitles();
    EXPECT_TRUE(rail->isVisible());
    EXPECT_EQ(rail->width(), originalWidth);
    auto* host = qobject_cast<QMainWindow*>(source->parentWidget());
    ASSERT_NE(host, nullptr);
    auto position = [&](QDockWidget* dock) {
        return QRect(dock->mapTo(&mw, QPoint(0, 0)), dock->size());
    };
    const auto left = position(source);
    const auto right = position(program);
    const auto lower = position(bin);
    const auto upper = position(effects);
    std::cout << "DUAL_MONITORS " << mw.width() << "x" << mw.height()
              << " source " << left.width() << "x" << left.height()
              << " program " << right.width() << "x" << right.height()
              << " effects " << upper.width() << " bin " << lower.width()
              << " meters " << meters->width() << std::endl;
    EXPECT_TRUE(source->isVisible() && program->isVisible() && meters->isVisible());
    EXPECT_EQ(host->dockWidgetArea(source), Qt::TopDockWidgetArea);
    EXPECT_EQ(host->dockWidgetArea(program), Qt::TopDockWidgetArea);
    EXPECT_EQ(host->dockWidgetArea(bin), Qt::LeftDockWidgetArea);
    EXPECT_LT(left.right(), right.left());
    EXPECT_LT(right.right(), upper.left());
    EXPECT_LT(left.bottom(), lower.top());
    EXPECT_NEAR(left.width(), right.width(), 8);
    EXPECT_NEAR(left.height(), right.height(), 2);
    EXPECT_GT(left.width(), 300);
    EXPECT_GT(left.height(), 160);
    for (auto* dock : timeline->dockWidgets()) {
        EXPECT_NE(dock->features() & QDockWidget::DockWidgetMovable, 0) << dock->windowTitle().toStdString();
        EXPECT_FALSE(dock->isHidden()) << dock->windowTitle().toStdString();
    }

    const auto imagePath = qEnvironmentVariable("ROUNDTABLE_WORKSPACE_SCREENSHOT");
    if (voice) {
        EXPECT_TRUE(voice->widget()->isAncestorOf(voiceForm));
        EXPECT_EQ(voice->widget()->objectName(), "WorkspaceVoiceScroll");
    }
    EXPECT_EQ(effects->minimumWidth(), 336);
    EXPECT_EQ(search->height(), 24);
    EXPECT_EQ(search->maximumWidth(), 200);
    const auto& dualColors = WorkspaceTheme::colors(true);
    EXPECT_EQ(dualColors.surface0, QColor(30, 30, 30));
    EXPECT_EQ(dualColors.dockTitleBg, dualColors.surface0);
    EXPECT_EQ(dualColors.clipVideo, clipVideo);
    EXPECT_EQ(dualColors.clipAudio, Theme::colors().clipAudio);
    EXPECT_EQ(dualColors.accent, QColor(36, 154, 255));
    EXPECT_EQ(ruler->height(), MiniTimeline::kCompactHeight);
    EXPECT_NEAR(upper.width(), 336, 4);
    EXPECT_NEAR(left.height(), 450, 5);
    auto* outline = timeline->findChild<QWidget*>("WorkspaceFocusOutline");
    ASSERT_NE(outline, nullptr);
    EXPECT_TRUE(outline->testAttribute(Qt::WA_TransparentForMouseEvents));
    EXPECT_EQ(right.left() - left.right() - 1, 3);
    if (!imagePath.isEmpty()) {
        const QString scenes = qEnvironmentVariable("ROUNDTABLE_WORKSPACE_SCENES");
        if (!scenes.isEmpty()) {
            auto sourceFrame = reviewFrame(scenes + "/source.png");
            auto programFrame = reviewFrame(scenes + "/program.png");
            ASSERT_TRUE(sourceFrame && programFrame);
            mw.sourceMonitor()->loadSequence(1, "Shoreline.mov", 9 * second, 24, 960, 540,
                [sourceFrame](auto...) { return [sourceFrame] { return SourceMonitor::Picture{sourceFrame}; }; });
            mw.sourceMonitor()->scrubToFrame(128);
            std::vector<std::filesystem::path> shots, sounds;
            for (const auto* name : {"Coastal ridge", "Shoreline", "Beacon", "Breakwater", "Afterglow"}) {
                const auto path = projects.filePath(QString::fromLatin1(name) + ".png");
                ASSERT_TRUE(QFile::copy(scenes + "/source.png", path));
                shots.emplace_back(path.toStdWString());
            }
            MixdownResult audio;
            audio.sampleRate = 48000;
            audio.channels = 1;
            audio.totalFrames = second;
            audio.duration = 1.0;
            audio.samples.resize(second);
            for (const auto* name : {"Narration", "Surf", "Undertow"}) {
                sounds.emplace_back(projects.filePath(QString::fromLatin1(name) + ".wav").toStdWString());
                ASSERT_TRUE(AudioMixdown::writeWav(audio, sounds.back()));
            }
            mw.projectBin()->addFilesToNamedBin(shots, "Footage");
            mw.projectBin()->addFilesToNamedBin(sounds, "Sound");
            mw.timelinePanel()->playheadMoved(14 * second + second / 2);
            if (auto* tree = mw.projectBin()->findChild<QTreeWidget*>()) tree->expandAll();
            QTest::qWait(120);
            for (auto* track : mw.timelinePanel()->findChildren<TimelineTrackWidget*>())
                track->setWaveformCache(&waveforms);
            mw.programMonitor()->viewport()->displayFrame(programFrame);
            for (auto* meter : meters->findChildren<VUMeter*>())
                meter->setLevels({0.55f, 0.42f});
        }
        EXPECT_TRUE(mw.grab().save(imagePath));
    }

    mw.resize(1366, 768);
    QTest::qWait(50);
    EXPECT_LT(mw.width(), 1600);
    EXPECT_LT(source->width(), left.width());
    EXPECT_LT(program->width(), right.width());
    for (auto* dock : {source, program}) {
        for (const auto* name : {"MonitorButtonRow", "MonitorInfoRow"}) {
            auto* row = dock->findChild<QWidget*>(name);
            ASSERT_NE(row, nullptr);
            for (auto* item : row->findChildren<QWidget*>(QString(), Qt::FindDirectChildrenOnly)) {
                if (!item->isVisible() || item->isWindow()) continue;
                EXPECT_TRUE(row->rect().contains(item->geometry()))
                    << dock->objectName().toStdString() << " " << name
                    << " width=" << row->width() << " " << item->metaObject()->className()
                    << " x=" << item->x() << " right=" << item->geometry().right();
            }
        }
    }
    mw.resize(1600, 900);
    QTest::qWait(50);
    for (const QString& name : {QString("Scopes"), QString("Captions"), QString("Tier List")}) {
        SCOPED_TRACE(name.toStdString());
        auto* panel = mw.dockForPanel(name);
        ASSERT_NE(panel, nullptr);
        ASSERT_TRUE(panel->close());
        auto* submenu = workspacesMenu(mw);
        ASSERT_NE(submenu, nullptr);
        auto* window = qobject_cast<QMenu*>(submenu->parentWidget());
        ASSERT_NE(window, nullptr);
        QAction* reopen = nullptr;
        for (auto* item : window->actions())
            if (item->text() == name) reopen = item;
        ASSERT_NE(reopen, nullptr);
        ASSERT_FALSE(reopen->isChecked());
        reopen->trigger();
        EXPECT_FALSE(panel->isHidden());
    }

    const auto buttons = rail->findChild<QButtonGroup*>()->buttons();
    ASSERT_EQ(buttons.size(), kPageCount);
    const Page pages[] = {Page::Projects, Page::Characters, Page::Audio,
                          Page::ComfyUI, Page::Timeline, Page::Export};
    for (int i = 0; i < kPageCount; ++i) {
        auto* button = buttons.at(i);
        EXPECT_TRUE(button->isVisible());
        EXPECT_FALSE(button->accessibleName().isEmpty());
        EXPECT_FALSE(button->toolTip().isEmpty());
        button->click();
        EXPECT_EQ(mw.currentPage(), pages[i]);
        EXPECT_TRUE(button->isChecked());
    }
    mw.setCurrentPage(Page::Timeline);
    EXPECT_TRUE(buttons.at(4)->isChecked());

    // Moving and closing panels in this mode must only affect this mode.
    host->addDockWidget(Qt::RightDockWidgetArea, bin);
    meters->hide();
    QTest::qWait(60);
    mw.setCurrentPage(Page::Audio);
    mw.saveWorkspace("last_session");
    EXPECT_EQ(appSettings().value("workspace/last_session/dockState").toByteArray(), priorState);
    EXPECT_EQ(appSettings().value("WorkspacePresets/USE_AS_DEFAULT/dockState").toByteArray(), priorState);
    EXPECT_TRUE(appSettings().contains("WorkspaceLayouts/DualMonitors/dockState"));

    action = workspaceAction(mw, "Dual Monitors");
    ASSERT_NE(action, nullptr);
    ASSERT_TRUE(action->isChecked());
    action->trigger();
    QTest::qWait(60);
    ASSERT_FALSE(mw.dualMonitorWorkspaceActive());
    EXPECT_FALSE(WorkspaceTheme::enabled(source));
    EXPECT_EQ(timeline->styleSheet(), priorStyle);
    EXPECT_EQ(mw.effectControlsPanel()->clip(), selected);
    EXPECT_EQ(selected->duration(), 8 * second);
    EXPECT_EQ(ruler->height(), UiScale::px(MiniTimeline::kBarHeight));
    EXPECT_EQ(timeline->findChild<QWidget*>("WorkspaceFocusOutline"), nullptr);
    EXPECT_EQ(effects->minimumWidth(), originalInspectorMinimum);
    if (voice) EXPECT_EQ(voice->widget(), voiceForm);
    EXPECT_EQ(search->styleSheet(), searchStyle);
    EXPECT_EQ(search->height(), 22);
    EXPECT_EQ(search->maximumWidth(), QWIDGETSIZE_MAX);
    EXPECT_EQ(program->titleBarWidget()->sizeHint().height(), originalProgramTitleHeight);
    EXPECT_EQ(mw.menuBar()->styleSheet(), menuStyle);
    EXPECT_EQ(rail->width(), originalWidth);
    EXPECT_TRUE(rail->isVisible());
    EXPECT_TRUE(meters->isHidden());
    EXPECT_EQ(mw.dockForPanel("Project Bin"), bin);
    EXPECT_EQ(mw.dockForPanel("Program Monitor"), program);
    EXPECT_EQ(mw.dockForPanel("Source Monitor"), source);
    action = workspaceAction(mw, "Dual Monitors");
    ASSERT_NE(action, nullptr);
    action->trigger();
    QTest::qWait(60);
    EXPECT_TRUE(meters->isHidden());
    EXPECT_EQ(host->dockWidgetArea(bin), Qt::RightDockWidgetArea);
    checkMonitorTitles();
    auto* reset = workspaceAction(mw, "Reset Dual Monitors Layout");
    ASSERT_NE(reset, nullptr);
    reset->trigger();
    QTest::qWait(80);
    EXPECT_TRUE(meters->isVisible());
    EXPECT_EQ(host->dockWidgetArea(bin), Qt::LeftDockWidgetArea);
    auto* editing = workspaceAction(mw, "Editing");
    ASSERT_NE(editing, nullptr);
    EXPECT_EQ(editing->shortcut(), QKeySequence(Qt::ALT | Qt::SHIFT | Qt::Key_2));
    editing->trigger();
    EXPECT_FALSE(mw.dualMonitorWorkspaceActive());
    EXPECT_TRUE(rail->isVisible());
    EXPECT_TRUE(meters->isVisible());
    EXPECT_EQ(qApp->styleSheet(), applicationStyle);
}

TEST_F(MainWindowTest, DualMonitorsRestylesLiveAndNewControlsWithoutLosingState)
{
    Theme::apply();
    Timeline sequence;
    auto* track = sequence.addVideoTrack("Video");
    auto clip = std::make_unique<VideoClip>();
    clip->setDuration(48000);
    clip->setColor(0xffb56936);
    auto* selected = track->addClip(std::move(clip));
    MainWindow mw;
    mw.setAttribute(Qt::WA_DontShowOnScreen);
    mw.setTimeline(&sequence);
    mw.buildPanels();
    mw.buildMenuBar();
    mw.resize(1600, 900);
    mw.setCurrentPage(Page::Timeline);
    mw.show();
    QTest::qWait(60);

    auto* ws = mw.timelineWorkspace();
    auto* bin = mw.projectBin()->findChild<QTreeWidget*>();
    auto* browser = ws->effectsPanel();
    auto* inspector = mw.effectControlsPanel();
    ASSERT_TRUE(bin && browser && inspector);
    auto* search = browser->findChild<QLineEdit*>();
    ASSERT_NE(search, nullptr);
    const auto browserStyle = browser->browserTree()->styleSheet();
    const auto searchStyle = search->styleSheet();
    const auto originalSearchWidth = search->maximumWidth();
    const auto originalSearchHeight = search->height();
    const int originalDuration = bin->columnWidth(2);
    bin->setColumnWidth(1, 91);
    search->setText("blur");
    inspector->setClip(selected, track);
    auto checkRows = [&](int height) {
        const auto rows = inspector->findChildren<PropertyRow*>();
        ASSERT_FALSE(rows.isEmpty());
        for (auto* row : rows)
            EXPECT_EQ(row->height(), height);
    };
    auto checkTabs = [&](int height) {
        int count = 0;
        for (auto* tabs : ws->findChildren<QTabBar*>()) {
            if (!tabs->property("roundtableDockTabBar").toBool() || !tabs->isVisible()) continue;
            ++count;
            EXPECT_EQ(tabs->height(), height);
        }
        EXPECT_GT(count, 0);
    };
    checkRows(28);
    for (int pass = 0; pass < 2; ++pass) {
        SCOPED_TRACE(pass);
        auto* action = workspaceAction(mw, "Dual Monitors");
        ASSERT_TRUE(action);
        action->trigger();
        QTest::qWait(60);
        ASSERT_TRUE(mw.dualMonitorWorkspaceActive());
        EXPECT_EQ(search->height(), 24);
        EXPECT_EQ(search->maximumWidth(), 200);
        EXPECT_EQ(search->text(), "blur");
        EXPECT_EQ(bin->columnWidth(1), 91);
        checkRows(23);
        checkTabs(25);
        // Toggle the selection after entering the workspace. A freshly
        // populated inspector must use the same density as the existing one.
        inspector->setClip(nullptr);
        inspector->setClip(selected, track);
        QTest::qWait(20);
        checkRows(23);
        if (pass == 1) bin->setColumnWidth(2, 108);

        action = workspaceAction(mw, "Dual Monitors");
        ASSERT_TRUE(action);
        action->trigger();
        QTest::qWait(60);
        ASSERT_FALSE(mw.dualMonitorWorkspaceActive());
        EXPECT_EQ(search->height(), originalSearchHeight);
        EXPECT_EQ(search->maximumWidth(), originalSearchWidth);
        EXPECT_EQ(search->text(), "blur");
        EXPECT_EQ(search->styleSheet(), searchStyle);
        EXPECT_EQ(browser->browserTree()->styleSheet(), browserStyle);
        EXPECT_EQ(bin->columnWidth(1), 91);
        EXPECT_EQ(bin->columnWidth(2), pass == 0 ? originalDuration : 108);
        EXPECT_EQ(selected->color(), 0xffb56936u);
        EXPECT_EQ(inspector->clip(), selected);
        checkRows(28);
        checkTabs(Theme::metrics().panelHeaderHeight);
    }
}

TEST_F(MainWindowTest, BuiltinWorkspacesRestoreDefaultPositionsAndTheirOwnPanels)
{
    MainWindow mw;
    mw.setAttribute(Qt::WA_DontShowOnScreen);
    mw.buildPanels();
    mw.buildMenuBar();
    mw.resize(1600, 900);
    mw.setCurrentPage(Page::Timeline);
    mw.show();
    QTest::qWait(50);
    auto* bin = mw.dockForPanel("Project Bin");
    auto* controls = mw.dockForPanel("Effect Controls");
    auto* grade = mw.dockForPanel("Color Correction");
    auto* scopes = mw.dockForPanel("Scopes");
    auto* graphics = mw.dockForPanel("Graphics Editor");
    ASSERT_TRUE(bin && controls && grade && scopes && graphics);
    auto* host = qobject_cast<QMainWindow*>(bin->parentWidget());
    ASSERT_NE(host, nullptr);
    host->addDockWidget(Qt::LeftDockWidgetArea, bin);
    auto settings = appSettings();
    settings.beginGroup("WorkspacePresets/USE_AS_DEFAULT");
    mw.timelineWorkspace()->saveDockLayout(settings);
    const auto initial = settings.value("dockState").toByteArray();
    ASSERT_FALSE(initial.isEmpty());
    settings.endGroup();
    host->addDockWidget(Qt::RightDockWidgetArea, bin);
    settings.beginGroup("WorkspacePresets/Right");
    mw.timelineWorkspace()->saveDockLayout(settings);
    settings.endGroup();
    settings.sync();

    auto apply = [&](const QString& name) {
        auto* action = workspaceAction(mw, name);
        ASSERT_NE(action, nullptr) << name.toStdString();
        action->trigger();
    };
    apply("Assembly");
    EXPECT_EQ(host->dockWidgetArea(bin), Qt::LeftDockWidgetArea);
    EXPECT_FALSE(bin->isHidden());
    EXPECT_TRUE(controls->isHidden());
    apply("Color");
    EXPECT_FALSE(grade->isHidden());
    EXPECT_FALSE(scopes->isHidden());
    EXPECT_TRUE(bin->isHidden());
    apply("Effects");
    EXPECT_FALSE(graphics->isHidden());
    EXPECT_TRUE(grade->isHidden());
    apply("Audio");
    apply("Editing");
    EXPECT_FALSE(controls->isHidden());
    ASSERT_TRUE(mw.restoreWorkspacePreset("Right"));
    QTest::qWait(60);
    EXPECT_EQ(host->dockWidgetArea(bin), Qt::RightDockWidgetArea);
    EXPECT_FALSE(bin->isHidden());
    EXPECT_EQ(settings.value("WorkspacePresets/USE_AS_DEFAULT/dockState").toByteArray(), initial);
}

TEST_F(MainWindowTest, DualMonitorsPreservesCollapsedRailAndDoesNotReplaceStartup)
{
    Theme::apply();
    MainWindow mw;
    mw.setAttribute(Qt::WA_DontShowOnScreen);
    mw.buildPanels();
    mw.buildMenuBar();
    mw.resize(1440, 860);
    appSettings().setValue("workspace/last_session/navCollapsed", true);
    mw.applyDefaultLayout();
    mw.show();
    QTest::qWait(60);
    auto* rail = mw.findChild<NavRail*>();
    ASSERT_TRUE(rail && rail->isVisible());
    EXPECT_EQ(rail->width(), NavRail::kCollapsedWidth);
    auto* dual = workspaceAction(mw, "Dual Monitors");
    ASSERT_NE(dual, nullptr);
    dual->trigger();
    ASSERT_TRUE(mw.dualMonitorWorkspaceActive());
    // An immediately selected different preset must beat the queued first layout.
    // Switch again before any queued layout callbacks can run.
    auto* assembly = workspaceAction(mw, "Assembly");
    ASSERT_NE(assembly, nullptr);
    assembly->trigger();
    QTest::qWait(80);
    EXPECT_FALSE(mw.dualMonitorWorkspaceActive());
    EXPECT_TRUE(rail->isVisible());
    EXPECT_EQ(rail->width(), NavRail::kCollapsedWidth);
    auto* effects = mw.dockForPanel("Effect Controls");
    auto* source = mw.dockForPanel("Source Monitor");
    auto* program = mw.dockForPanel("Program Monitor");
    ASSERT_TRUE(effects && source && program);
    EXPECT_TRUE(effects->isHidden());
    EXPECT_FALSE(program->isHidden());

    dual = workspaceAction(mw, "Dual Monitors");
    ASSERT_NE(dual, nullptr);
    dual->trigger();
    QTest::qWait(80);
    auto* host = qobject_cast<QMainWindow*>(source->parentWidget());
    ASSERT_NE(host, nullptr);
    EXPECT_EQ(host->dockWidgetArea(source), Qt::TopDockWidgetArea);
    EXPECT_EQ(host->dockWidgetArea(program), Qt::TopDockWidgetArea);
    EXPECT_FALSE(effects->isHidden());
    EXPECT_NEAR(source->width(), program->width(), 8);
    mw.applyDefaultLayout();
    EXPECT_EQ(mw.currentPage(), Page::Projects);
    EXPECT_FALSE(mw.dualMonitorWorkspaceActive());
    EXPECT_EQ(rail->width(), NavRail::kCollapsedWidth);
}

TEST_F(MainWindowTest, DualMonitorsPreservesDeferredPresetAndBundledLayoutOnClose)
{
    // closeEvent arms the production process-wide eight-second shutdown
    // watchdog. Never let it terminate the next test in the same process.
    const auto* suite = ::testing::UnitTest::GetInstance();
    if (suite->test_to_run_count() > 1) {
        const auto* current = suite->current_test_info();
        const QString filter = QStringLiteral("--gtest_filter=%1.%2")
            .arg(current->test_suite_name(), current->name());
        QProcess child;
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.start(QCoreApplication::applicationFilePath(), {filter});
        ASSERT_TRUE(child.waitForStarted()) << child.errorString().toStdString();
        ASSERT_TRUE(child.waitForFinished(120000)) << child.readAll().toStdString();
        EXPECT_EQ(child.exitStatus(), QProcess::NormalExit);
        EXPECT_EQ(child.exitCode(), 0) << child.readAll().toStdString();
        return;
    }
    Theme::apply();
    MainWindow mw;
    mw.setAttribute(Qt::WA_DontShowOnScreen);
    mw.buildPanels();
    mw.buildMenuBar();
    mw.resize(1600, 900);
    mw.setCurrentPage(Page::Timeline);
    mw.show();
    QTest::qWait(60);

    auto* bin = mw.dockForPanel("Project Bin");
    auto* meters = mw.dockForPanel("Audio Meters");
    ASSERT_TRUE(bin && meters);
    auto* host = qobject_cast<QMainWindow*>(bin->parentWidget());
    ASSERT_NE(host, nullptr);
    host->addDockWidget(Qt::RightDockWidgetArea, bin);
    meters->hide();
    auto preset = appSettings();
    preset.beginGroup("WorkspacePresets/My edit");
    mw.timelineWorkspace()->saveDockLayout(preset);
    const auto saved = preset.value("dockState").toByteArray();
    ASSERT_FALSE(saved.isEmpty());

    host->addDockWidget(Qt::LeftDockWidgetArea, bin);
    meters->show();
    mw.setCurrentPage(Page::Audio);
    mw.restoreWorkspacePreset("My edit");
    // The hidden preset is pending until the timeline has real dimensions.
    auto* dual = workspaceAction(mw, "Dual Monitors");
    ASSERT_NE(dual, nullptr);
    dual->trigger();
    QTest::qWait(80);
    ASSERT_TRUE(mw.dualMonitorWorkspaceActive());
    EXPECT_EQ(host->dockWidgetArea(bin), Qt::LeftDockWidgetArea);
    EXPECT_FALSE(meters->isHidden());

    dual = workspaceAction(mw, "Dual Monitors");
    ASSERT_NE(dual, nullptr);
    dual->trigger();
    QTest::qWait(60);
    EXPECT_FALSE(mw.dualMonitorWorkspaceActive());
    EXPECT_EQ(host->dockWidgetArea(bin), Qt::RightDockWidgetArea);
    EXPECT_TRUE(meters->isHidden());

    auto bundledLayout = [] {
        QFile file(QCoreApplication::applicationDirPath() + "/assets/default_layout.bin");
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    const auto initial = bundledLayout();
    dual = workspaceAction(mw, "Dual Monitors");
    ASSERT_NE(dual, nullptr);
    dual->trigger();
    ASSERT_TRUE(mw.dualMonitorWorkspaceActive());
    meters->hide();
    ASSERT_TRUE(mw.close());
    EXPECT_EQ(bundledLayout(), initial);
    EXPECT_EQ(preset.value("dockState").toByteArray(), saved);
    EXPECT_FALSE(appSettings().contains("workspace/last_session/dockState"));
    EXPECT_TRUE(appSettings().value("WorkspaceLayouts/DualMonitors/closedDocks")
                    .toStringList().contains("Audio Meters"));
}

TEST_F(MainWindowTest, WorkspaceDefaultLayout)
{
    MainWindow mw;
    mw.buildPanels();
    mw.applyDefaultLayout();

    // Default layout starts on Projects page
    EXPECT_EQ(mw.currentPage(), Page::Projects);
}

TEST_F(MainWindowTest, PageNavigation)
{
    MainWindow mw;
    mw.buildPanels();

    mw.setCurrentPage(Page::Projects);
    EXPECT_EQ(mw.currentPage(), Page::Projects);

    mw.setCurrentPage(Page::Audio);
    EXPECT_EQ(mw.currentPage(), Page::Audio);

    mw.setCurrentPage(Page::Characters);
    EXPECT_EQ(mw.currentPage(), Page::Characters);

    mw.setCurrentPage(Page::Export);
    EXPECT_EQ(mw.currentPage(), Page::Export);

    mw.setCurrentPage(Page::Timeline);
    EXPECT_EQ(mw.currentPage(), Page::Timeline);

    mw.setCurrentPage(Page::ComfyUI);
    EXPECT_EQ(mw.currentPage(), Page::ComfyUI);
}

TEST_F(MainWindowTest, SidebarCollapsesToStripsThatStillSwitchPages)
{
    Theme::apply();
    MainWindow mw;
    mw.setAttribute(Qt::WA_DontShowOnScreen);
    mw.buildPanels();
    mw.resize(1600, 1300);
    mw.show();
    QTest::qWait(60);

    auto* rail = mw.findChild<NavRail*>();
    ASSERT_NE(rail, nullptr);
    const auto pages = rail->findChild<QButtonGroup*>()->buttons();
    ASSERT_EQ(pages.size(), kPageCount);
    QToolButton* toggle = nullptr;
    for (auto* button : rail->findChildren<QToolButton*>())
        if (!pages.contains(button)) toggle = button;
    ASSERT_NE(toggle, nullptr);

    auto checkPages = [&] {
        for (auto* button : pages) {
            SCOPED_TRACE(button->text().toStdString());
            EXPECT_TRUE(rail->rect().contains(button->geometry()));
            QTest::mouseClick(button, Qt::LeftButton);
            EXPECT_TRUE(button->isChecked());
            EXPECT_EQ(static_cast<int>(mw.currentPage()),
                      rail->findChild<QButtonGroup*>()->id(button));
        }
    };

    EXPECT_FALSE(rail->isCollapsed());
    EXPECT_EQ(rail->width(), NavRail::kOpenWidth);
    const int openHeight = pages.first()->height();
    EXPECT_GE(openHeight, 70);
    checkPages();

    // Collapsing must not take the keyboard away from the page in use.
    auto* focused = mw.focusWidget();
    QTest::mouseClick(toggle, Qt::LeftButton);
    QTest::qWait(30);
    EXPECT_EQ(mw.focusWidget(), focused);
    EXPECT_TRUE(rail->isCollapsed());
    EXPECT_EQ(rail->width(), NavRail::kCollapsedWidth);
    EXPECT_EQ(pages.first()->height(), openHeight);
    EXPECT_EQ(mw.currentPage(), Page::Export);
    checkPages();

    QTest::mouseClick(toggle, Qt::LeftButton);
    QTest::qWait(30);
    EXPECT_FALSE(rail->isCollapsed());
    EXPECT_EQ(rail->width(), NavRail::kOpenWidth);
    checkPages();
}

TEST_F(MainWindowTest, SidebarStaysAsLeftWhenAProjectOpens)
{
    MainWindow mw;
    mw.buildPanels();
    auto* rail = mw.findChild<NavRail*>();
    ASSERT_NE(rail, nullptr);

    // Older versions saved the sidebar with each project.
    mw.saveWorkspace("project/Old");
    EXPECT_FALSE(appSettings().contains("workspace/project/Old/navCollapsed"));
    appSettings().setValue("workspace/project/Old/navCollapsed", true);
    ASSERT_TRUE(mw.restoreWorkspace("project/Old"));
    EXPECT_FALSE(rail->isCollapsed());

    // The next start brings it back as it was.
    rail->setCollapsed(true);
    mw.saveWorkspace("last_session");
    rail->setCollapsed(false);
    mw.applyDefaultLayout();
    EXPECT_TRUE(rail->isCollapsed());
}

// The app adds the Shot Composer as a seventh page button.
TEST_F(MainWindowTest, SidebarFitsTheSmallestWindow)
{
    Theme::apply();
    NavRail rail;
    for (const char* name : {"Projects", "Characters", "Script Sync", "ComfyUI", "Timeline", "Export"})
        rail.addPage(NavRail::Icon::Projects, name, Qt::yellow);
    auto* composer = rail.addPage(NavRail::Icon::ShotComposer, "Shot Composer", Qt::cyan, 2);
    rail.setAttribute(Qt::WA_DontShowOnScreen);
    rail.show();

    for (const bool collapsed : {false, true}) {
        SCOPED_TRACE(collapsed ? "collapsed" : "open");
        rail.setCollapsed(collapsed);
        QTest::qWait(20);
        // The main window is never shorter than 720; menu and status bar take the rest.
        EXPECT_LE(rail.minimumSizeHint().height(), 640);
        EXPECT_EQ(rail.layout()->indexOf(composer), 2);
        // A tall window leaves the buttons at their normal size.
        rail.resize(rail.width(), 1300);
        QTest::qWait(20);
        EXPECT_EQ(composer->height(), composer->sizeHint().height());
    }
}

TEST_F(MainWindowTest, PageCount)
{
    MainWindow mw;
    EXPECT_EQ(mw.pageCount(), 6);   // … EXPORT, COMFYUI
}

TEST_F(MainWindowTest, WorkspaceSaveRestore)
{
    MainWindow mw;
    mw.buildPanels();
    mw.applyDefaultLayout();
    mw.saveWorkspace("test_layout");

    bool ok = mw.restoreWorkspace("test_layout");
    EXPECT_TRUE(ok);
}

TEST_F(MainWindowTest, WorkspaceRestoreNonexistent)
{
    MainWindow mw;
    EXPECT_FALSE(mw.restoreWorkspace("does_not_exist_xyz"));
}

// ═════════════════════════════════════════════════════════════════════════════
// Undo/Redo integration
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(MainWindowTest, UndoRedoWithCommandStack)
{
    MainWindow mw;
    CommandStack stack;
    mw.setCommandStack(&stack);

    // No crash when undo with empty stack
    mw.menuBar(); // Ensure menu constructed
    // Direct call should be safe
    EXPECT_FALSE(stack.canUndo());
    EXPECT_FALSE(stack.canRedo());
}

TEST_F(MainWindowTest, BinImportAndFolderUndoLeaveTimelineAudioInstalled)
{
    Timeline timeline;
    CommandStack stack;
    AudioEngine engine;
    PlaybackController playback;
    playback.setTimeline(&timeline);
    playback.setAudioEngine(&engine);
    MainWindow mw;
    mw.setCommandStack(&stack);
    mw.setTimeline(&timeline);
    mw.setAudioEngine(&engine);
    mw.setPlaybackController(&playback);
    mw.buildPanels();
    auto* bin = mw.projectBin();
    ASSERT_NE(bin, nullptr);
    bin->setCommandStack(&stack);
    bin->addFilesToNamedBin({"folder-item.wav"}, QStringLiteral("Folder"));
    auto* tree = bin->findChild<MediaDragTreeWidget*>();
    ASSERT_NE(tree, nullptr);
    tree->resize(800, 600);
    tree->show();
    QApplication::processEvents();

    auto samples = std::make_shared<std::vector<float>>(48000, 0.25f);
    AudioTrackSource source;
    source.sampleBuffer = samples;
    source.samples = samples->data();
    source.totalFrames = samples->size();
    source.channels = 1;
    engine.setTrackSources({source});
    engine.seekToFrame(1234);
    const auto revision = engine.trackSourcesRevision();
    auto expectUndisturbed = [&] {
        EXPECT_TRUE(engine.hasTrackSources());
        EXPECT_EQ(engine.trackSourcesRevision(), revision);
        EXPECT_EQ(engine.currentFrame(), 1234);
    };
    auto drop = [&](const QMimeData& mime, QPoint point, Qt::DropAction action) {
        QDragEnterEvent enter(point, action, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(tree->viewport(), &enter);
        QDropEvent event(point, action, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(tree->viewport(), &event);
        return event.isAccepted();
    };
    QMimeData imported;
    imported.setUrls({QUrl::fromLocalFile(QDir::tempPath() + "/bin-import-a.wav"),
                      QUrl::fromLocalFile(QDir::tempPath() + "/bin-import-b.wav")});
    ASSERT_TRUE(drop(imported, QPoint(700, 550), Qt::CopyAction));
    ASSERT_EQ(stack.undoDescription(), "Import Media");
    expectUndisturbed();
    ASSERT_TRUE(QMetaObject::invokeMethod(&mw, "onUndo", Qt::DirectConnection));
    expectUndisturbed();
    ASSERT_TRUE(QMetaObject::invokeMethod(&mw, "onRedo", Qt::DirectConnection));
    expectUndisturbed();

    QTreeWidgetItem* file = nullptr;
    QTreeWidgetItem* folder = nullptr;
    for (int i = 0; i < tree->topLevelItemCount(); ++i) {
        auto* item = tree->topLevelItem(i);
        if (item->text(0) == "Folder") folder = item;
        else if (!item->data(0, Qt::UserRole + 2).toBool()) file = item;
    }
    ASSERT_NE(file, nullptr);
    ASSERT_NE(folder, nullptr);
    QMimeData moved;
    moved.setData("application/x-roundtable-tree-item-ptrs",
                  QByteArray::number(reinterpret_cast<quintptr>(file)));
    ASSERT_TRUE(drop(moved, tree->visualItemRect(folder).center(), Qt::MoveAction));
    ASSERT_EQ(stack.undoDescription(), "Move Bin Items");
    expectUndisturbed();
    ASSERT_TRUE(QMetaObject::invokeMethod(&mw, "onUndo", Qt::DirectConnection));
    expectUndisturbed();
    ASSERT_TRUE(QMetaObject::invokeMethod(&mw, "onRedo", Qt::DirectConnection));
    expectUndisturbed();
    QApplication::processEvents();
    expectUndisturbed();
}

// ═════════════════════════════════════════════════════════════════════════════
// App + MainWindow integration
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(MainWindowTest, AppFullIntegration)
{
    App app;
    EXPECT_TRUE(app.init());
    EXPECT_TRUE(app.createMainWindow());

    auto* mw = app.mainWindow();
    ASSERT_NE(mw, nullptr);
    EXPECT_EQ(mw->dockCount(), 16);
    EXPECT_NE(mw->timelinePanel(), nullptr);
    EXPECT_NE(mw->exportPanel(), nullptr);
    EXPECT_NE(mw->projectPanel(), nullptr);
    EXPECT_EQ(mw->pageCount(), 6);   // … EXPORT, COMFYUI
}

// Real app wiring: click the empty space between two V1 clips, press
// Delete (and Backspace) — the gap must ripple closed, like Premiere. The
// reported failure: a floating dock (Scopes) held window activation +
// keyboard focus on its combo box, so clicking the timeline never moved
// focus and every shortcut was swallowed as "typing in a combo".
TEST_F(MainWindowTest, DeleteClosesSelectedGapWhenFloatingDockHeldFocus)
{
    for (const int key : {int(Qt::Key_Delete), int(Qt::Key_Backspace)}) {
        App app;
        ASSERT_TRUE(app.init());
        ASSERT_TRUE(app.createMainWindow());
        auto* mw = app.mainWindow();
        ASSERT_NE(mw, nullptr);
        auto* ws = mw->timelineWorkspace();
        ASSERT_NE(ws, nullptr);
        Timeline* tl = ws->timeline();
        ASSERT_NE(tl, nullptr);
        auto* panel = ws->timelinePanel();
        ASSERT_NE(panel, nullptr);

        size_t v1 = SIZE_MAX;
        for (size_t i = 0; i < tl->trackCount(); ++i) {
            const Track* t = tl->track(i);
            if (t->type() == TrackType::Video && !t->isDivider() && !t->isCaptionTrack()) {
                v1 = i;
                break;
            }
        }
        ASSERT_NE(v1, SIZE_MAX);
        constexpr int64_t kSec = 48000;
        auto a = std::make_unique<VideoClip>();
        a->setTimelineIn(0);
        a->setDuration(kSec);
        tl->track(v1)->addClip(std::move(a));
        auto b = std::make_unique<VideoClip>();
        b->setTimelineIn(3 * kSec);
        b->setDuration(kSec);
        const uint64_t bId = tl->track(v1)->addClip(std::move(b))->id();

        mw->resize(1600, 1000);
        mw->show();
        mw->setCurrentPage(Page::Timeline);
        for (int i = 0; i < 5; ++i) QApplication::processEvents();
        panel->refreshTrackContents();
        panel->layoutEngine().setPixelsPerSecond(100.0);
        panel->layoutEngine().setScrollX(0.0);
        panel->notifyZoomChanged();
        QApplication::processEvents();

        // Another window owns activation + keyboard focus: floating Scopes
        // with its combo box focused (restored workspaces leave floating
        // docks — even hidden ones — holding activation like this).
        auto* scopes = ws->dockForPanel(QStringLiteral("Scopes"));
        ASSERT_NE(scopes, nullptr);
        const bool wasFloating = scopes->isFloating();
        scopes->setFloating(true);
        scopes->show();
        scopes->activateWindow();
        ASSERT_TRUE(QTest::qWaitForWindowActive(scopes, 3000));
        auto* combo = scopes->findChild<QComboBox*>();
        ASSERT_NE(combo, nullptr);
        combo->setFocus(Qt::OtherFocusReason);
        QApplication::processEvents();
        ASSERT_EQ(QApplication::focusWidget(), combo);

        TimelineTrackWidget* w = nullptr;
        for (auto* tw : panel->findChildren<TimelineTrackWidget*>())
            if (tw->trackIndex() == v1) w = tw;
        ASSERT_NE(w, nullptr);
        const int x = qRound(panel->layoutEngine().timeToPixelX(2 * kSec));
        QTest::mouseClick(w, Qt::LeftButton, Qt::NoModifier, QPoint(x, w->height() / 2));
        (void)QTest::qWaitForWindowActive(mw, 1000);
        QApplication::processEvents();
        ASSERT_TRUE(panel->gapSelection().active);

        // Qt delivers keys to the focus widget — whatever it is now.
        QWidget* target = QApplication::focusWidget() ? QApplication::focusWidget() : w;
        QTest::keyClick(target, static_cast<Qt::Key>(key));
        QApplication::processEvents();

        const Track* t = tl->track(v1);
        const size_t bi = t->findClipIndexById(bId);
        ASSERT_LT(bi, t->clipCount());
        EXPECT_EQ(t->clip(bi)->timelineIn(), kSec) << "key=" << key;

        scopes->setFloating(wasFloating);
        mw->hide();
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// StatusBar
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(MainWindowTest, StatusBarExists)
{
    MainWindow mw;
    EXPECT_NE(mw.statusBar(), nullptr);
}

// ═════════════════════════════════════════════════════════════════════════════
// Dock nesting enabled
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(MainWindowTest, CharacterBrowserAccessor)
{
    MainWindow mw;
    mw.buildPanels();
    EXPECT_NE(mw.characterBrowser(), nullptr);
}

TEST_F(MainWindowTest, ProjectPanelAccessor)
{
    MainWindow mw;
    mw.buildPanels();
    EXPECT_NE(mw.projectPanel(), nullptr);
}

TEST_F(MainWindowTest, AudioSyncEditDuringVerifiedSaveVetoesCloseAndResavesLiveData)
{
    CommandStack commands;
    MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    auto& controller = mw.projectController();
    auto project = Project::createNew("Episode");
    const auto path = QFileInfo(projects.filePath("Episode.rtp")).filesystemFilePath();
    project->setFilePath(path);
    ASSERT_TRUE(controller.setCurrentProject(std::move(project)));
    ASSERT_TRUE(mw.audioSync()->loadScript("ALICE: First recording.\n"));
    auto& seed = mw.audioSync()->pipeline().seed;
    seed = 101;
    ASSERT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Saved);
    const auto first = mw.audioSync()->serializeToBlob();
    seed = 202;
    const auto second = mw.audioSync()->serializeToBlob();
    ASSERT_NE(first, second);

    ProjectSerializer serializer;
    ProjectController::SaveServices services;
    services.askUnsaved = [] { return QMessageBox::Save; };
    services.write = [&](const Project& source, const std::filesystem::path& target,
                         const ProjectSaveState& state, bool overwrite, std::string& error) {
        const bool ok = serializer.saveWithState(source, target, state, overwrite, error);
        seed = 101; // The live edit returned to the previous baseline during the write.
        return ok;
    };
    QString failure;
    services.reportFailure = [&](const QString& message) { failure = message; };
    controller.setSaveServices(std::move(services));
    EXPECT_FALSE(controller.checkUnsavedChanges());
    EXPECT_TRUE(failure.contains("Audio changed"));
    auto saved = serializer.load(path);
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->audioSyncBlob(), second);
    EXPECT_TRUE(mw.currentProject()->audioSessions()->hasUnsavedChanges());
    EXPECT_EQ(mw.audioSync()->serializeToBlob(), first);

    controller.setSaveServices({});
    ASSERT_EQ(controller.saveProject().status, ProjectController::SaveStatus::Saved);
    saved = serializer.load(path);
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->audioSyncBlob(), first);
    EXPECT_FALSE(mw.currentProject()->audioSessions()->hasUnsavedChanges());
}
