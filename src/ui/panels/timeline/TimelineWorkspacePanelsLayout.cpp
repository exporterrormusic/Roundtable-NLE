#include "InitialLayout.h"
#include "Settings.h"
/*
 * TimelineWorkspacePanelsLayout.cpp — Dock layout arrangement
 * extracted from TimelineWorkspacePanels.cpp::buildPanels().
 *
 * Contains: arrangeDockLayout() — arranges all docks in Premiere Pro
 * default layout, installs edge splitter, wires toolbar tool buttons.
 */

#include "panels/timeline/TimelineWorkspace.h"
#include "Theme.h"
#include "panels/timeline/DockBehavior.h"
#include "panels/timeline/DockLayoutManager.h"
#include "panels/timeline/TimelinePanel.h"

#include <QDockWidget>
#include <QTabBar>
#include <QToolButton>

#include "widgets/ToolGroupButton.h"

namespace rt {

void TimelineWorkspace::arrangeDockLayout()
{
    auto* dockProjectBin=m_dockWidgets.value("Project Bin");
    auto* dockSourceMonitor=m_dockWidgets.value("Source Monitor");
    auto* dockProgramMonitor=m_dockWidgets.value("Program Monitor");
    auto* dockEffectControls=m_dockWidgets.value("Effect Controls");
    auto* dockAudioMeters=m_dockWidgets.value("Audio Meters");
    m_defaultDockState=studio2::initial::fallback(m_dockWidgets);
    if(m_defaultDockState.isEmpty()) return;
    // Enable tab drag-to-undock
    auto* tabDragFilter = new DockTabDragFilter(m_innerMainWindow, m_innerMainWindow);
    auto* tabBarWatcher = new DockTabBarWatcher(m_innerMainWindow, m_innerMainWindow);
    tabBarWatcher->setWorkspace(this);
    tabBarWatcher->setDragFilter(tabDragFilter);

    // -- Full-height edge docking -----------------------------------------
    m_edgeSplitter = new QSplitter(Qt::Horizontal, this);
    Theme::styleThinSplitter(m_edgeSplitter, 2, Theme::colors().border, Theme::colors().accent);
    m_edgeSplitter->setChildrenCollapsible(false);
    m_edgeSplitter->addWidget(m_innerMainWindow);
    tabBarWatcher->watchColumns(m_edgeSplitter);
    auto* edgeWatcher = new DockEdgeDragWatcher(m_innerMainWindow, m_edgeSplitter, m_edgeSplitter);
    tabDragFilter->setEdgeDragWatcher(edgeWatcher);

    QElapsedTimer startupClock;
    startupClock.start();
    auto localSettings=rt::appSettings();
    auto preferred=studio2::layouts::read(localSettings,studio2::layouts::startup);
    bool prepared=studio2::initial::prepare(m_edgeSplitter,m_innerMainWindow,m_dockWidgets,preferred,
        [this](QMainWindow *column){installEdgeGuard(column);});
    if(!prepared) {
        for(auto *dock:m_dockWidgets) m_innerMainWindow->addDockWidget(Qt::TopDockWidgetArea,dock);
        m_innerMainWindow->restoreState(m_defaultDockState,4);
        for(auto *dock:m_dockWidgets) dock->show();
    }
    spdlog::info("Timeline initial layout prepared={} in {} ms",prepared,startupClock.elapsed());
    // Set initial dock sizes
    dockProjectBin->setMinimumWidth(180);
    dockSourceMonitor->setMinimumWidth(200);
    dockProgramMonitor->setMinimumWidth(200);
    dockEffectControls->setMinimumWidth(400);
    if (dockAudioMeters) {
        dockAudioMeters->setMaximumWidth(200);
        dockAudioMeters->setMinimumWidth(80);
    }

    // -- Wire toolbar/tool buttons to TimelinePanel -----------------------
    auto connectTool = [this](QToolButton* btn, EditTool tool) {
        connect(btn, &QToolButton::clicked, this, [this, tool]() {
            if (m_timelinePanel) m_timelinePanel->setActiveTool(tool);
        });
    };

    if (m_toolButtons[0])
        connectTool(m_toolButtons[0], EditTool::Selection);
    if (m_toolButtons[1])
        connectTool(m_toolButtons[1], EditTool::Ripple);
    if (m_toolButtons[2])
        connectTool(m_toolButtons[2], EditTool::Rolling);
    if (m_toolButtons[3])
        connectTool(m_toolButtons[3], EditTool::Razor);
    if (m_toolButtons[4])
        connectTool(m_toolButtons[4], EditTool::Slip);
    if (m_toolButtons[5])
        connectTool(m_toolButtons[5], EditTool::Slide);
    if (m_toolButtons[6])
        connectTool(m_toolButtons[6], EditTool::Text);
    if (m_toolButtons[7])
        connectTool(m_toolButtons[7], EditTool::Zoom);
    if (auto* maskTools = dynamic_cast<ToolGroupButton*>(m_toolButtons[8])) {
        maskTools->setActivateHandler([this](int toolId) {
            if (m_timelinePanel)
                m_timelinePanel->setActiveTool(static_cast<EditTool>(toolId));
        });
    }

    // Sync tool buttons when tool is changed via keyboard shortcut
    if (m_timelinePanel) {
        connect(m_timelinePanel, &TimelinePanel::toolChanged,
                this, [=](EditTool tool) {
            auto* btnSel  = m_toolButtons[0];
            auto* btnRip  = m_toolButtons[1];
            auto* btnRoll = m_toolButtons[2];
            auto* btnRaz  = m_toolButtons[3];
            auto* btnSlip = m_toolButtons[4];
            auto* btnSli2 = m_toolButtons[5];
            auto* btnTxt  = m_toolButtons[6];
            auto* btnZm   = m_toolButtons[7];
            auto* btnMask = dynamic_cast<ToolGroupButton*>(m_toolButtons[8]);
            if (btnSel)  btnSel->setChecked(tool == EditTool::Selection);
            if (btnRip)  btnRip->setChecked(tool == EditTool::Ripple);
            if (btnRoll) btnRoll->setChecked(tool == EditTool::Rolling);
            if (btnRaz)  btnRaz->setChecked(tool == EditTool::Razor);
            if (btnSlip) btnSlip->setChecked(tool == EditTool::Slip);
            if (btnSli2) btnSli2->setChecked(tool == EditTool::Slide);
            if (btnTxt)  btnTxt->setChecked(tool == EditTool::Text);
            if (btnZm)   btnZm->setChecked(tool == EditTool::Zoom);
            if (btnMask) btnMask->syncToId(static_cast<int>(tool));
        });
    }
}

void TimelineWorkspace::installEdgeGuard(QMainWindow* edgeCol)
{
    if (!edgeCol || !m_innerMainWindow) return;
    auto* guard = EdgeColumnGuard::forColumn(edgeCol);
    if (!guard)
        guard = new EdgeColumnGuard(edgeCol, m_innerMainWindow);
    for (auto* dock : edgeCol->findChildren<QDockWidget*>()) {
        if (!dock->isFloating())
            guard->watchDock(dock);
    }
}

} // namespace rt
