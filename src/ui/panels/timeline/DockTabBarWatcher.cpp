/*
 * DockTabBarWatcher.cpp — extracted from DockBehavior.cpp.
 *
 * Forces no-elide, scroll-buttons on dock tab bars, enables tab
 * context menus (Close Tab), and watches for newly-added QTabBars
 * in dock containers.
 */

#include "panels/timeline/DockBehavior.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "Theme.h"
#include "WorkspaceTheme.h"
#include <QSplitter>

#include <QApplication>
#include <QDockWidget>
#include <QMainWindow>
#include <QTabBar>
#include <QMenu>
#include <QMouseEvent>
#include <QPointer>
#include <QCoreApplication>
#include <QChildEvent>
#include <QContextMenuEvent>
#include <QEvent>
#include <QStyle>
#include <QTimer>

#include <spdlog/spdlog.h>

// ═════════════════════════════════════════════════════════════════════════════
//  DockTabBarWatcher
// ═════════════════════════════════════════════════════════════════════════════

DockTabBarWatcher::DockTabBarWatcher(QMainWindow* host, QObject* parent)
    : QObject(parent), m_host(host)
{
    connect(qApp, &QApplication::focusChanged, this,
            [this](QWidget*, QWidget* now) { updateFocusedPanel(now); });
    if (m_host) m_host->installEventFilter(this);
    scanHosts();
}

void DockTabBarWatcher::setWorkspace(rt::TimelineWorkspace* ws)
{
    // The same dock widgets move between the main host and outer columns.
    // Keep weak references so a focus event during teardown cannot walk
    // through a partially destroyed TimelineWorkspace.
    m_docks.clear();
    if (ws)
        for (auto* dock : ws->dockWidgets()) m_docks.append(dock);
    updateFocusedPanel(QApplication::focusWidget());
}

void DockTabBarWatcher::watchColumns(QSplitter* splitter)
{
    m_splitter = splitter;
    if (splitter) splitter->installEventFilter(this);
    scanHosts();
}

void DockTabBarWatcher::setDragFilter(QObject* df)
{
    m_dragFilter = df;
    if (!df) return;
    for (const auto& bar : m_bars)
        if (bar) bar->installEventFilter(df);
}

void DockTabBarWatcher::scheduleScan()
{
    if (m_scanPending) return;
    m_scanPending = true;
    QTimer::singleShot(0, this, [this] {
        m_scanPending = false;
        scanHosts();
    });
}

void DockTabBarWatcher::scanHosts()
{
    if (!m_host) return;
    m_bars.removeIf([](const auto& bar) { return bar.isNull(); });
    auto scan = [this](QMainWindow* window) {
        if (!window) return;
        if (window != m_host && !window->property("_rtWatchDockTabs").toBool()) {
            window->setProperty("_rtWatchDockTabs", true);
            window->installEventFilter(this);
        }
        for (auto* bar : window->findChildren<QTabBar*>(QString(), Qt::FindDirectChildrenOnly))
            watchTabBar(bar);
    };
    scan(m_host);
    if (m_splitter) {
        for (int i = 0; i < m_splitter->count(); ++i) {
            auto* column = qobject_cast<QMainWindow*>(m_splitter->widget(i));
            if (column != m_host) scan(column);
        }
    }
}

void DockTabBarWatcher::watchTabBar(QTabBar* tabBar)
{
    if (!isDockTabBar(tabBar)) return;
    if (!m_bars.contains(tabBar)) {
        m_bars.append(tabBar);
        tabBar->installEventFilter(this);
        setupTabBar(tabBar);
    }
    forceSettings(tabBar);
    refreshTabBarState(tabBar);
}

bool DockTabBarWatcher::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_splitter || watched == m_host || qobject_cast<QMainWindow*>(watched)) {
        // Qt creates and recycles its bars while rebuilding the dock tree.
        // Wait until construction and layout are finished before inspecting it.
        if (event->type() == QEvent::ChildAdded || event->type() == QEvent::Show ||
            event->type() == QEvent::LayoutRequest)
            scheduleScan();
        return false;
    }
    if (auto* tabBar = qobject_cast<QTabBar*>(watched); isDockTabBar(tabBar)) {
        switch (event->type()) {
        case QEvent::Show:
        case QEvent::StyleChange:
            scheduleScan();
            break;
        case QEvent::MouseButtonPress: {
            auto* me = static_cast<QMouseEvent*>(event);
            const int tabIdx = tabBar->tabAt(me->position().toPoint());
            if (tabIdx >= 0)
                setActiveDock(dockForTab(tabBar, tabIdx));
            break;
        }
        case QEvent::ContextMenu: {
            auto* ce = static_cast<QContextMenuEvent*>(event);
            int tabIdx = tabBar->tabAt(tabBar->mapFromGlobal(ce->globalPos()));
            if (tabIdx >= 0) {
                showTabContextMenu(tabBar, tabIdx, ce->globalPos());
                return true;
            }
            break;
        }
        default:
            break;
        }
    }
    return false;
}

void DockTabBarWatcher::showTabContextMenu(QTabBar* tabBar, int tabIdx,
                                            const QPoint& globalPos)
{
    QPointer<QDockWidget> dock = dockForTab(tabBar, tabIdx);
    if (!dock) return;
    QMenu menu(tabBar);
    menu.addAction(QObject::tr("Close Tab"), [dock]() {
        if (dock) dock->close();
    });
    menu.exec(globalPos);
}

void DockTabBarWatcher::forceSettings(QTabBar* tabBar)
{
    if (m_configuring) return;
    m_configuring = true;
    // Visibility belongs to QMainWindow. In particular, a tab group with
    // one remaining panel uses the standalone title, not a second header.
    if (tabBar->elideMode() != Qt::ElideNone) tabBar->setElideMode(Qt::ElideNone);
    if (tabBar->expanding()) tabBar->setExpanding(false);
    if (!tabBar->usesScrollButtons()) tabBar->setUsesScrollButtons(true);
    m_configuring = false;
}

void DockTabBarWatcher::setupTabBar(QTabBar* tabBar)
{
    if (!tabBar) return;
    if (tabBar->property("_rt_ctx_menu").toBool()) return;
    tabBar->setProperty("_rt_ctx_menu", true);
    tabBar->setProperty("roundtableDockTabBar", true);
    rt::WorkspaceTheme::styleDockTabs(tabBar, rt::WorkspaceTheme::enabled(tabBar));
    tabBar->setMovable(true);
    tabBar->setTabsClosable(false);
    if (m_dragFilter)
        tabBar->installEventFilter(m_dragFilter);

    connect(tabBar, &QTabBar::currentChanged, this,
            [this, tabBar](int index) {
                if (tabBar->property("panelBarActive").toBool()) {
                    setActiveDock(dockForTab(tabBar, index));
                    return;
                }
                refreshTabBarState(tabBar);
            });

    tabBar->style()->unpolish(tabBar);
    tabBar->style()->polish(tabBar);
}

QList<QDockWidget*> DockTabBarWatcher::registeredDocks() const
{
    if (m_docks.isEmpty())
        return m_host ? m_host->findChildren<QDockWidget*>() : QList<QDockWidget*>{};
    QList<QDockWidget*> docks;
    for (const auto& dock : m_docks)
        if (dock) docks.append(dock.data());
    return docks;
}

bool DockTabBarWatcher::isDockTabBar(QTabBar* bar) const
{
    if (!bar || !m_host) return false;
    auto* owner = qobject_cast<QMainWindow*>(bar->parentWidget());
    return owner && (owner == m_host ||
        (m_splitter && owner->parentWidget() == m_splitter && m_splitter->indexOf(owner) >= 0));
}

QDockWidget* DockTabBarWatcher::dockForTab(QTabBar* tabBar, int tabIdx) const
{
    if (!tabBar || tabIdx < 0 || tabIdx >= tabBar->count()) return nullptr;
    const QString title = tabBar->tabText(tabIdx);
    for (auto* dock : registeredDocks()) {
        if (dock && dock->parentWidget() == tabBar->parentWidget() && dock->windowTitle() == title)
            return dock;
    }
    return nullptr;
}

void DockTabBarWatcher::updateFocusedPanel(QWidget* focusedWidget)
{
    for (QWidget* widget = focusedWidget; widget; widget = widget->parentWidget()) {
        if (auto* dock = qobject_cast<QDockWidget*>(widget)) {
            setActiveDock(dock);
            return;
        }
        if (auto* tabBar = qobject_cast<QTabBar*>(widget)) {
            if (tabBar->property("roundtableDockTabBar").toBool()) {
                setActiveDock(dockForTab(tabBar, tabBar->currentIndex()));
                return;
            }
        }
    }
}

void DockTabBarWatcher::setActiveDock(QDockWidget* dock)
{
    if (!dock || dock == m_activeDock) return;

    const auto docks = registeredDocks();
    if (!docks.contains(dock)) return;

    m_activeDock = dock;
    for (auto* candidate : docks) {
        if (!candidate) continue;
        const bool active = candidate == m_activeDock;
        if (candidate->property("panelFocused").toBool() != active) {
            candidate->setProperty("panelFocused", active);
            if (candidate->titleBarWidget())
                candidate->titleBarWidget()->update();
        }
    }

    const auto bars = m_bars;
    for (const auto& bar : bars)
        if (bar) refreshTabBarState(bar);
}

void DockTabBarWatcher::refreshTabBarState(QTabBar* tabBar)
{
    if (!tabBar || !tabBar->property("roundtableDockTabBar").toBool()) return;
    const bool active = dockForTab(tabBar, tabBar->currentIndex()) == m_activeDock;
    if (tabBar->property("panelBarActive").toBool() == active) return;
    tabBar->setProperty("panelBarActive", active);
    // The compact workspace uses an independent outline. Its selected
    // tabs look identical across focus changes, so avoid relayout on hover.
    if (rt::WorkspaceTheme::enabled(tabBar)) return;
    tabBar->style()->unpolish(tabBar);
    tabBar->style()->polish(tabBar);
    tabBar->update();
}

// ═════════════════════════════════════════════════════════════════════════════
