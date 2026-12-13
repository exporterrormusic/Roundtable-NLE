/*
 * TimelineWorkspaceDock.cpp — Dock/workspace persistence functions extracted
 * from TimelineWorkspace.cpp.
 *
 * Contains: saveDockLayout(), restoreDockLayout(), resetToDefaultDockLayout(),
 * doResetToDefaultDockLayout(), showEvent().
 */

#include "panels/timeline/TimelineWorkspace.h"
#include "panels/timeline/DockLayoutManager.h"
#include "panels/timeline/PanelMaximizeController.h"

#include "panels/effects/EffectsPanel.h"
#include "panels/monitors/ProgramMonitor.h"

#include "Settings.h"
#include "WorkspaceTheme.h"
#include "UiScale.h"
#include "panels/project/ProjectBin.h"

#include <QDynamicPropertyChangeEvent>
#include <QPainter>
#include <QPointer>
#include <QTabBar>

#include <QApplication>
#include <QBoxLayout>
#include <QCoreApplication>
#include <QDockWidget>
#include <QMainWindow>
#include <QLabel>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QScrollArea>
#include <QSplitter>
#include <QScopeGuard>
#include "panels/timeline/DockBehavior.h"
#include <QTemporaryDir>
#include <QTimer>

#include <spdlog/spdlog.h>

namespace rt {

namespace {
// Draw above the workspace instead of adding borders to the individual
// panels. Focus changes must never resize a viewport or take keyboard focus.
class WorkspaceOutline final : public QWidget
{
public:
    WorkspaceOutline(TimelineWorkspace* workspace, QWidget* center)
        : QWidget(workspace), m_center(center), m_target(center)
    {
        setObjectName(QStringLiteral("WorkspaceFocusOutline"));
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
        setFocusPolicy(Qt::NoFocus);
        center->installEventFilter(this);
        for (auto* dock : workspace->dockWidgets())
            dock->installEventFilter(this);
        connect(qApp, &QApplication::focusChanged, this,
                [this](QWidget*, QWidget* now) { followFocus(now); });
        followFocus(QApplication::focusWidget());
        schedulePlacement();
    }

protected:
    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (event->type() == QEvent::DynamicPropertyChange &&
            static_cast<QDynamicPropertyChangeEvent*>(event)->propertyName() == "panelFocused" &&
            object->property("panelFocused").toBool()) {
            selectTarget(qobject_cast<QWidget*>(object));
        } else if (object == m_target &&
                   (event->type() == QEvent::Move || event->type() == QEvent::Resize ||
                    event->type() == QEvent::Show || event->type() == QEvent::Hide ||
                    event->type() == QEvent::ParentChange || event->type() == QEvent::Destroy)) {
            schedulePlacement();
        }
        return false;
    }

    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setPen(QPen(QColor(54, 121, 183), 1));
        painter.drawRect(rect().adjusted(0, 0, -1, -1));
    }

private:
    void followFocus(QWidget* widget)
    {
        auto* host = parentWidget();
        if (!widget || !host) return;
        // The track event filter sends keyboard focus to TimelineWorkspace
        // itself so its shortcuts still work after using a floating panel.
        if (widget == host) {
            selectTarget(m_center.data());
            return;
        }
        if (!host->isAncestorOf(widget) || widget->window() != host->window()) return;
        for (auto* current = widget; current; current = current->parentWidget()) {
            if (current == m_center || qobject_cast<QDockWidget*>(current)) {
                selectTarget(current);
                break;
            }
        }
    }

    void selectTarget(QWidget* target)
    {
        if (target == m_target) return;
        m_target = target;
        schedulePlacement();
    }

    void schedulePlacement()
    {
        // One hover can change both panelFocused and keyboard focus, then
        // move the tab strip. Use the final target and bounds after layout.
        if (m_placementPending) return;
        m_placementPending = true;
        QTimer::singleShot(0, this, [this] {
            m_placementPending = false;
            place();
        });
    }

    void place()
    {
        auto* target = m_target.data();
        auto* host = parentWidget();
        if (!target || !host || !host->isAncestorOf(target) ||
            target->window() != host->window() || !target->isVisibleTo(host)) {
            if (!isHidden()) hide();
            return;
        }
        QRect bounds(target->mapTo(host, QPoint()), target->size());
        if (auto* dock = qobject_cast<QDockWidget*>(target);
            dock && dock->titleBarWidget() && dock->titleBarWidget()->isHidden()) {
            // The dock group's tab strip is a sibling of its content.
            const auto bars = target->parentWidget()->findChildren<QTabBar*>(
                QString(), Qt::FindDirectChildrenOnly);
            for (auto* bar : bars) {
                if (!bar->isVisibleTo(host) || bar->currentIndex() < 0 ||
                    bar->tabText(bar->currentIndex()) != dock->windowTitle()) continue;
                bounds |= QRect(bar->mapTo(host, QPoint()), bar->size());
                break;
            }
        }
        if (bounds.width() <= 4 || bounds.height() <= 4 || !bounds.intersects(host->rect())) {
            if (!isHidden()) hide();
            return;
        }
        // Moving the ring between equal-size panels needs no mask or
        // stacking change. In particular, don't raise it over native video
        // windows each time a child of the current panel gains focus.
        if (geometry() != bounds) setGeometry(bounds);
        if (m_maskSize != bounds.size()) {
            m_maskSize = bounds.size();
            setMask(QRegion(rect()).subtracted(QRegion(rect().adjusted(1, 1, -1, -1))));
        }
        if (isHidden()) {
            show();
            raise();
        }
    }

    QPointer<QWidget> m_center;
    QPointer<QWidget> m_target;
    QSize m_maskSize;
    bool m_placementPending{false};
};
} // namespace

void TimelineWorkspace::setDualMonitorAppearance(bool active)
{
    if (active == WorkspaceTheme::enabled(this)) return;
    if (!active) {
        delete m_workspaceOutline;
        m_workspaceOutline = nullptr;
    }
    if (auto* inspector = dockForPanel("Effect Controls")) {
        if (active) m_standardInspectorMinimum = inspector->minimumWidth();
        inspector->setMinimumWidth(active ? 336 : m_standardInspectorMinimum);
    }
    // A tab group inherits the minimum height of its tallest page, even
    // when that page is in the background. Let the voice form scroll on
    // compact layouts instead of taking picture space away from both monitors.
    if (auto* voice = dockForPanel("Voice Generator")) {
        if (active) {
            auto* form = voice->widget();
            auto* scroll = new QScrollArea(voice);
            scroll->setObjectName("WorkspaceVoiceScroll");
            scroll->setFrameShape(QFrame::NoFrame);
            scroll->setWidgetResizable(true);
            voice->setWidget(scroll);
            scroll->setWidget(form);
            scroll->show();
        } else if (auto* scroll = qobject_cast<QScrollArea*>(voice->widget());
                   scroll && scroll->objectName() == QStringLiteral("WorkspaceVoiceScroll")) {
            auto* form = scroll->takeWidget();
            voice->setWidget(form);
            form->show();
            delete scroll;
        }
    }
    if (auto* meters = dockForPanel("Audio Meters")) {
        auto* container = meters->widget();
        WorkspaceTheme::toggleRules(container, active, QStringLiteral(
            "QWidget { background: #1e1e1e; }"));
        if (auto* units = container->findChild<QLabel*>())
            WorkspaceTheme::toggleRules(units, active, QStringLiteral(
                "QLabel { background: #1e1e1e; color: #b4b4b4; font-size: 11px; }"));
    }
    WorkspaceTheme::apply(this, active);
    UiScale::rescaleAllRegisteredWidgets();
    for (const auto& name : {"Source Monitor", "Program Monitor"}) {
        auto* monitor = dockForPanel(name);
        if (!monitor) continue;
        auto* info = monitor->findChild<QWidget*>("MonitorInfoRow");
        if (!info || !info->layout()) continue;
        const int x = active ? 8 : UiScale::px(8);
        const int y = active ? 3 : UiScale::px(3);
        info->layout()->setContentsMargins(x, y, x, y);
        info->layout()->setSpacing(active ? 6 : UiScale::px(6));
    }
    if (m_projectBin) m_projectBin->setDualMonitorAppearance(active);
    if (m_effectsPanel) m_effectsPanel->setDualMonitorAppearance(active);
    refreshTimelineAppearance();
    if (active && m_innerMainWindow && m_innerMainWindow->centralWidget())
        m_workspaceOutline = new WorkspaceOutline(this, m_innerMainWindow->centralWidget());
}

void TimelineWorkspace::saveDockLayout(QSettings& settings)
{
    if (!m_dockLayoutManager) return;

    // If a panel is maximized, the inner QMainWindow's dock layout is broken:
    // all sibling docks are hidden for the maximized panel.  Save using the
    // pre-maximize snapshot so the restored layout is correct.
    const QByteArray& preMax = m_panelMaximize->preMaximizeDockState();
    if (m_panelMaximize->isMaximized() && !preMax.isEmpty()) {
        spdlog::info("saveDockLayout: panel is maximized, using pre-maximize dock state ({} bytes)",
                     preMax.size());
        m_dockLayoutManager->save(settings, preMax, m_panelMaximize->preMaximizeClosedDocks(),
                                  m_panelMaximize.get());
    } else {
        m_dockLayoutManager->save(settings);
    }
}

void TimelineWorkspace::cancelDockDrag()
{
    if (!m_edgeSplitter) return;
    if (auto* watcher = m_edgeSplitter->findChild<DockEdgeDragWatcher*>(
            QString(), Qt::FindDirectChildrenOnly))
        watcher->cancelTracking();
}

bool TimelineWorkspace::restoreDockLayout(QSettings& settings)
{
    if (!m_dockLayoutManager || settings.value("dockState").toByteArray().isEmpty())
        return false;
    m_pendingDualMonitorLayout = false;
    cancelDockDrag();
    cancelPendingDefaultLayoutReset();
    clearDockMaximize();
    return m_dockLayoutManager->restore(settings);
}

void TimelineWorkspace::clearDockMaximize()
{
    if (!m_panelMaximize || !m_panelMaximize->isMaximized()) return;
    // restoreState handles dock visibility, but it cannot unhide the
    // central timeline or the inner host hidden by a maximized edge panel.
    m_panelMaximize->clear();
    m_innerMainWindow->show();
    if (auto* central = m_innerMainWindow->centralWidget()) central->show();
}

void TimelineWorkspace::applyDualMonitorLayout()
{
    if (!m_innerMainWindow || !m_dockLayoutManager) return;
    cancelDockDrag();
    cancelPendingDefaultLayoutReset();
    m_dockLayoutManager->clearPendingState();
    m_pendingDualMonitorLayout = !isVisible();
    if (m_pendingDualMonitorLayout) return;

    // A save or workspace switch can follow immediately in the same event.
    // Finish the visible arrangement before returning to the caller.
    if (layout()) layout()->activate();
    arrangeDualMonitorDocks();
}

void TimelineWorkspace::arrangeDualMonitorDocks()
{
    auto* host = m_innerMainWindow;
    auto* source = m_dockWidgets.value("Source Monitor");
    auto* program = m_dockWidgets.value("Program Monitor");
    auto* controls = m_dockWidgets.value("Effect Controls");
    auto* properties = m_dockWidgets.value("Properties");
    auto* bin = m_dockWidgets.value("Project Bin");
    auto* voice = m_dockWidgets.value("Voice Generator");
    auto* tools = m_dockWidgets.value("Tools");
    auto* meters = m_dockWidgets.value("Audio Meters");
    if (!host || !source || !program || !controls || !bin || !tools || !meters)
        return;

    clearDockMaximize();
    removeDockEdgeColumns();
    // Keep the original widgets, signal bindings, drag filters and timeline.
    // Calling arrangeDockLayout() here would install those a second time.
    for (auto* dock : m_dockWidgets) {
        if (dock->isFloating()) dock->setFloating(false);
        host->removeDockWidget(dock);
    }
    host->setCorner(Qt::TopLeftCorner, Qt::TopDockWidgetArea);
    host->setCorner(Qt::TopRightCorner, Qt::TopDockWidgetArea);
    host->addDockWidget(Qt::TopDockWidgetArea, source);
    host->splitDockWidget(source, program, Qt::Horizontal);
    host->splitDockWidget(program, controls, Qt::Horizontal);
    host->addDockWidget(Qt::LeftDockWidgetArea, bin);
    host->splitDockWidget(bin, tools, Qt::Horizontal);
    host->addDockWidget(Qt::RightDockWidgetArea, meters);

    // Split before tabifying. Qt otherwise adds a split partner as a tab.
    if (voice) host->tabifyDockWidget(bin, voice);
    auto* lastTab = controls;
    if (properties) {
        host->tabifyDockWidget(controls, properties);
        lastTab = properties;
    }
    for (auto* dock : m_dockWidgets) {
        if (dock == source || dock == program || dock == controls || dock == properties ||
            dock == bin ||
            dock == tools || dock == meters || dock == voice) continue;
        host->tabifyDockWidget(lastTab, dock);
        lastTab = dock;
    }
    for (auto* dock : m_dockWidgets) dock->show();
    bin->raise();
    controls->raise();

    // L2 proportions at 1600x900, respecting panel minimums and the current
    // available geometry. No fixed dimensions or resize hooks after setup.
    host->layout()->activate();
    const int width = host->width();
    const int sidebar = qMax(controls->minimumWidth(), qRound(width * 336.0 / 1550.0));
    const int monitor = qMax(1, (width - sidebar) / 2);
    host->resizeDocks({source, program, controls}, {monitor, monitor, sidebar}, Qt::Horizontal);
    host->resizeDocks({bin, tools, meters}, {qRound(width * 332.0 / 1550.0), 52, 90},
                      Qt::Horizontal);
    // Reserve the lower row first. Also request its height explicitly
    // so QMainWindow does not use a previous group's preferred height.
    const int top = qMin(450, qRound(host->height() * 0.54));
    host->resizeDocks({source, bin}, {top, qMax(1, host->height() - top - 3)}, Qt::Vertical);
    host->layout()->activate();
}

void TimelineWorkspace::resetToDefaultDockLayout(const QStringList& visible, const QString& raiseTab)
{
    if (!m_innerMainWindow || m_defaultDockState.isEmpty()) return;
    cancelDockDrag();
    m_defaultVisiblePanels = visible;
    m_defaultRaisedTab = raiseTab;
    m_pendingDualMonitorLayout = false;
    if (m_dockLayoutManager) m_dockLayoutManager->clearPendingState();

    // If the widget is not yet visible (e.g. called from applyDefaultLayout()
    // during startup before the Timeline page is shown), defer the actual
    // reset until showEvent so that Qt's dock widget restoreState() has a
    // valid window to work with.  Without this deferral, docks can end up
    // improperly positioned or hidden — manifesting as a timeline-maximized
    // layout with all other panels invisible.
    if (!isVisible() || width() < 100 || height() < 100) {
        spdlog::info("resetToDefaultDockLayout: widget not visible, deferring");
        m_pendingDefaultLayoutReset = true;
        return;
    }

    doResetToDefaultDockLayout();
}

void TimelineWorkspace::doResetToDefaultDockLayout()
{
    if (!m_innerMainWindow) return;
    m_pendingDefaultLayoutReset = false;
    m_pendingDualMonitorLayout = false;
    const bool repaint = updatesEnabled();
    if (repaint) setUpdatesEnabled(false);
    const auto resume = qScopeGuard([this, repaint] {
        if (repaint) setUpdatesEnabled(true);
    });
    clearDockMaximize();
    restoreDefaultDockPositions();

    // Built-ins share the user's default arrangement. Apply their panel set
    // only after the geometry has been restored, including on first show.
    if (!m_defaultVisiblePanels.isEmpty()) {
        for (auto it = m_dockWidgets.cbegin(); it != m_dockWidgets.cend(); ++it)
            it.value()->setVisible(m_defaultVisiblePanels.contains(it.key()));
        if (auto* dock = m_dockWidgets.value(m_defaultRaisedTab)) dock->raise();
        m_defaultVisiblePanels.clear();
        m_defaultRaisedTab.clear();
    }
    // Refresh the monitor once after the final layout settles.
    if (m_programMonitor) {
        if (!m_resetMonitorTimer) {
            m_resetMonitorTimer = new QTimer(this);
            m_resetMonitorTimer->setSingleShot(true);
            connect(m_resetMonitorTimer, &QTimer::timeout, this,
                    [this] { m_programMonitor->resetViewState(); });
        }
        m_resetMonitorTimer->start(0);
    }
}

void TimelineWorkspace::restoreDefaultDockPositions()
{

    // ── Try loading the user's canonical "USE_AS_DEFAULT" preset ────────
    // This is the designated default layout for ALL versions (dev, build,
    // published).  It is saved via Window > Workspace > Save Workspace as...
    // under the name "USE_AS_DEFAULT" and stored in QSettings under
    // WorkspacePresets/USE_AS_DEFAULT.
    {
        auto s = rt::appSettings();
        s.beginGroup(QStringLiteral("WorkspacePresets/USE_AS_DEFAULT"));
        if (m_dockLayoutManager && m_dockLayoutManager->restore(s)) return;
    }

    // ── Fall back to bundled default_layout.bin ─────────────────────────
    // This file is generated by running:
    //   roundtable.exe --load-preset USE_AS_DEFAULT --capture-workspace assets/default_layout.bin
    // and ships with the installer so published versions get the same
    // canonical layout as the dev build.  It is also saved on every close
    // so the installed version stays up to date.
    {
        QString bundledPath = QCoreApplication::applicationDirPath()
            + QStringLiteral("/assets/default_layout.bin");
        if (QFile::exists(bundledPath)) {
            spdlog::info("doResetToDefaultDockLayout: loading bundled "
                         "layout from {}", bundledPath.toStdString());
            QFile file(bundledPath);
            if (file.open(QIODevice::ReadOnly)) {
                QDataStream stream(&file);
                stream.setVersion(QDataStream::Qt_6_5);
                QByteArray iniData;
                stream >> iniData;
                file.close();
                if (!iniData.isEmpty()) {
                    QTemporaryDir tmpDir;
                    QString iniPath = tmpDir.filePath("workspace.ini");
                    {
                        QFile iniFile(iniPath);
                        if (iniFile.open(QIODevice::WriteOnly)) {
                            iniFile.write(iniData);
                            iniFile.close();
                        }
                    }
                    QSettings fileSettings(iniPath, QSettings::IniFormat);
                    fileSettings.beginGroup("workspace/last_session");
                    if (m_dockLayoutManager && m_dockLayoutManager->restore(fileSettings))
                        return;
                }
            }
        }
    }

    // ── Fall back to bare programmatic default ──────────────────────────
    if (m_defaultDockState.isEmpty()) return;

    // Forget any maximize state without restoring — the layout is being
    // reset wholesale below.
    m_panelMaximize->clear();

    removeDockEdgeColumns();

    // Show all dock widgets (in case some were closed)
    for (auto it = m_dockWidgets.constBegin(); it != m_dockWidgets.constEnd(); ++it) {
        auto* dock = it.value();
        if (dock->isFloating()) {
            dock->setFloating(false);
        }
        m_innerMainWindow->addDockWidget(Qt::TopDockWidgetArea, dock);
        dock->setVisible(true);
    }

    // Restore the initial programmatic dock state
    m_innerMainWindow->restoreState(m_defaultDockState, 4);

    // Make all docks visible again after restore
    for (auto it = m_dockWidgets.constBegin(); it != m_dockWidgets.constEnd(); ++it)
        it.value()->setVisible(true);

    spdlog::info("Dock layout reset to programmatic default");
}

void TimelineWorkspace::removeDockEdgeColumns()
{
    if (!m_edgeSplitter) return;
    for (int i = m_edgeSplitter->count() - 1; i >= 0; --i) {
        auto* mw = qobject_cast<QMainWindow*>(m_edgeSplitter->widget(i));
        if (!mw || mw == m_innerMainWindow) continue;
        for (auto* dock : mw->findChildren<QDockWidget*>()) {
            mw->removeDockWidget(dock);
            dock->setParent(this);
            dock->hide();
        }
        mw->hide();
        mw->setParent(nullptr);
        delete mw;
    }
}

void TimelineWorkspace::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);

    // If a default layout reset was deferred (because the widget was hidden
    // when resetToDefaultDockLayout() was called), apply it now that the
    // widget has real geometry so restoreState() works correctly.
    if (m_pendingDualMonitorLayout) {
        applyDualMonitorLayout();
    } else if (m_pendingDefaultLayoutReset) {
        m_pendingDefaultLayoutReset = false;
        if (m_dockLayoutManager)
            m_dockLayoutManager->clearPendingState();
        updateGeometry();
        // A6: targeted flush — see DockLayoutManager.cpp for rationale.
        QApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
        spdlog::info("showEvent: applying deferred default dock layout reset");
        doResetToDefaultDockLayout();
    } else if (m_dockLayoutManager) {
        // Apply any deferred dock layout state (from saved-layout restore).
        m_dockLayoutManager->applyPendingState();
    }
}

// ═════════════════════════════════════════════════════════════════════════════

} // namespace rt
