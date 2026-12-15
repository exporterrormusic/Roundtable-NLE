/*
 * MainWindowUINav.cpp — The sidebar, the page stack and switching between pages.
 */

#include "MainWindow.h"
#include "panels/timeline/TimelineWorkspace.h"

#include "Theme.h"
#include "widgets/NavRail.h"

// Delegated panel headers (for page-switch refresh)
#include "panels/monitors/ProgramMonitor.h"
#include "panels/characters/CharacterShotPanel.h"
#include "panels/characters/ShotComposer.h"
#include "panels/project/ProjectPanel.h"

#include <spdlog/spdlog.h>

#include <QButtonGroup>
#include <QFrame>
#include <QHBoxLayout>
#include <QStackedWidget>
#include <QToolButton>
#include <QWidget>

#include <iterator>

namespace rt {

void MainWindow::setupPageTabs()
{
    // Central widget: HBox with nav rail on left, content on right
    auto* centralContainer = new QWidget(this);
    auto* hbox = new QHBoxLayout(centralContainer);
    hbox->setContentsMargins(0, 0, 0, 0);
    hbox->setSpacing(0);

    m_navRail = new NavRail(centralContainer);
    m_navPages = new QButtonGroup(m_navRail);

    // Top to bottom. ComfyUI sits under Script Sync (it continues that page's
    // work) but keeps id 5 so saved "activePage" values stay valid.
    const struct { Page page; NavRail::Icon icon; QString name; QColor strip; } entries[] = {
        {Page::Projects,   NavRail::Icon::Projects,   tr("Projects"),    QColor(255, 200, 40)},
        {Page::Characters, NavRail::Icon::Characters, tr("Characters"),  QColor(180, 100, 255)},
        {Page::Audio,      NavRail::Icon::ScriptSync, tr("Script Sync"), QColor(80, 210, 120)},
        {Page::ComfyUI,    NavRail::Icon::ComfyUI,    tr("ComfyUI"),     QColor(255, 140, 40)},
        {Page::Timeline,   NavRail::Icon::Timeline,   tr("Timeline"),    QColor(70, 150, 255)},
        {Page::Export,     NavRail::Icon::Export,     tr("Export"),      QColor(240, 70, 70)},
    };
    static_assert(std::size(entries) == kPageCount);
    for (const auto& entry : entries)
        m_navPages->addButton(m_navRail->addPage(entry.icon, entry.name, entry.strip),
                              static_cast<int>(entry.page));
    connect(m_navPages, &QButtonGroup::idClicked, this,
            [this](int id) { setCurrentPage(static_cast<Page>(id)); });
    hbox->addWidget(m_navRail);

    // ── Stacked widget for page content ─────────────────────────────────
    m_pageStack = new QStackedWidget(centralContainer);
    m_pageStack->setFrameShape(QFrame::NoFrame);
    m_pageStack->setLineWidth(0);
    m_pageStack->setMidLineWidth(0);
    m_pageStack->setStyleSheet(QStringLiteral(
        "QStackedWidget { background: %1; border: none; padding: 0; margin: 0; }")
        .arg(Theme::hex(Theme::colors().surface1)));
    // Zero internal layout margins so child pages start at (0,0).
    if (auto* lay = m_pageStack->layout())
        lay->setContentsMargins(0, 0, 0, 0);
    hbox->addWidget(m_pageStack, 1);

    // Show the Projects page on startup
    setCurrentPage(Page::Projects);

    setCentralWidget(centralContainer);
}

void MainWindow::setCurrentPage(Page page)
{
    const int index = static_cast<int>(page);
    if (index < 0 || index >= kPageCount) return;

    m_currentPage = page;
    m_navPages->button(index)->setChecked(true);
    if (dualMonitorWorkspaceActive() && page != Page::Timeline &&
        m_pageStack->currentWidget() == m_timelineWorkspace)
        saveDualMonitorLayout();
    m_pageStack->setCurrentIndex(index);
    emit pageChanged(index);

    // When switching TO the Timeline page, force the Program Monitor to
    // re-composite so it doesn't show a stale frame from Shots/Export.
    // The VulkanViewport native HWND can retain stale content while hidden,
    // and the ExportPanel shares the same compositeFrame() callback which
    // may have overwritten the GPU compositor output.
    // Use requestRefresh() (not refresh()) so m_editSettleCounter is set,
    // giving the compositor ~240ms of retry window for late decodes after
    // a timeline-edit-heavy operation like audio export.
    if (page == Page::Timeline) {
        if (auto* pm = programMonitor())
            pm->requestRefresh();
        // The segment cache may have changed while we were away (e.g. an export
        // populated it via write-through), so re-probe and repaint the render
        // bar — otherwise it keeps showing its stale pre-export state.
        if (m_timelineWorkspace)
            m_timelineWorkspace->refreshRenderBar();
    }

    // When switching TO the Projects page, refresh the known-shows list so the
    // right-click "Assign to Show" submenu reflects shows added in COMPOSE.
    // Use ShotComposer::knownShows() (merges the _shows.json registry AND every
    // show used as a tag on shots) — not ShotPresetManager::knownShows(), which
    // is registry-only and misses shows that only exist as shot tags.
    if (page == Page::Projects && m_projectPanel &&
        m_characterShotPanel && m_characterShotPanel->shotComposer()) {
        m_projectPanel->setKnownShows(
            m_characterShotPanel->shotComposer()->knownShows());
    }

    // Log page switch
    static const char* pageNames[] = {"PROJECTS", "CHARACTERS", "AUDIO", "TIMELINE", "EXPORT", "COMFYUI"};
    static_assert(std::size(pageNames) == kPageCount);
    spdlog::debug("Switched to {} page", pageNames[index]);
}

} // namespace rt
