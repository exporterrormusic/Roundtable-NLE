#include <QElapsedTimer>
#include <QScopeGuard>
#include "DockBytes.h"
#include "DockRestore.h"
#include "InitialLayout.h"
/*
 * DockLayoutManager.cpp — Dock layout save / restore / deferred-apply.
 *
 * Extracted from TimelineWorkspace.cpp.
 */

#include "panels/timeline/DockLayoutManager.h"
#include "panels/timeline/PanelMaximizeController.h"

#include <QApplication>
#include <QDockWidget>
#include <QLayout>
#include <QMainWindow>
#include <QSettings>
#include <QSplitter>
#include <QStatusBar>
#include <QTabWidget>
#include <QWidget>

#include <algorithm>
#include <spdlog/spdlog.h>

namespace rt {

static constexpr int kDockStateVersion = 4;

static bool readyForRestore(const QWidget* host)
{
    return host && host->isVisible() && host->width() >= 100 && host->height() >= 100;
}

static bool restoreWindowState(QMainWindow* window, const QByteArray& state)
{
    for (int version = kDockStateVersion; version >= 0; --version)
        if (window->restoreState(state, version)) return true;
    return false;
}

static bool isHostedBy(const QDockWidget* dock, const QMainWindow* window)
{
    // QWidget::isAncestorOf stops at a floating window boundary. Follow
    // ownership through floating tabs as well as ordinary docked panels.
    for (auto* parent = dock->parentWidget(); parent; parent = parent->parentWidget())
        if (parent == window) return true;
    return false;
}

DockLayoutManager::DockLayoutManager(Config cfg)
    : m_cfg(std::move(cfg))
{
    m_restoreTimer.setSingleShot(true);
    if (m_cfg.hostWidget) {
        connect(&m_restoreTimer, &QTimer::timeout, m_cfg.hostWidget,
                [this] { applyPendingStateNow(); });
    }
}

// ─────────────────────────────────────────────────────────────────────
// save
// ─────────────────────────────────────────────────────────────────────
void DockLayoutManager::save(QSettings& settings,
                             const QByteArray& dockStateOverride,
                             QStringList closedDocks,
                             const PanelMaximizeController* maximize)
{
    if (!m_cfg.innerMainWindow) return;

    // Switching to Timeline and capturing its return layout can happen in
    // the same event, before the deferred first-show restore gets its turn.
    if (hasPendingState()) {
        applyPendingStateNow();
        if (hasPendingState()) {
            // A hidden host has no valid geometry. Preserve the requested
            // layout verbatim, without replacing it with the outgoing one.
            settings.setValue("dockState", m_pendingDockState);
            settings.setValue("edgeColumns", m_pendingEdgeColumns);
            settings.setValue("closedDocks", m_pendingClosedDocks);
            QVariantList sizes;
            for (int size : m_pendingSplitterSizes) sizes.append(size);
            settings.setValue("edgeSplitterSizes", sizes);
            settings.beginGroup("edgeColumnStates");
            settings.remove("");
            for (int i = 0; i < m_pendingEdgeColStates.size(); ++i)
                settings.setValue(QString::number(i), m_pendingEdgeColStates[i]);
            settings.endGroup();
            settings.beginGroup("floatingDocks");
            settings.remove("");
            for (auto it = m_pendingFloatingGeo.cbegin(); it != m_pendingFloatingGeo.cend(); ++it)
                settings.setValue(it.key() + "/geometry", it.value());
            settings.endGroup();
            return;
        }
    }

    // ── Collect edge-column metadata ─────────────────────────────────
    QStringList edgeMeta;

    if (m_cfg.edgeSplitter) {
        int hostIndex = m_cfg.edgeSplitter->indexOf(m_cfg.innerMainWindow);
        QList<int> splitterSizes = m_cfg.edgeSplitter->sizes();
        if (maximize && maximize->isMaximized() &&
            maximize->preMaximizeSplitterSizes().size() == splitterSizes.size())
            splitterSizes = maximize->preMaximizeSplitterSizes();
        QVariantList sizeList;

        settings.beginGroup("edgeColumnStates");
        settings.remove("");  // clear stale entries
        int edgeIdx = 0;

        for (int i = 0; i < m_cfg.edgeSplitter->count(); ++i) {
            auto* mw = qobject_cast<QMainWindow*>(m_cfg.edgeSplitter->widget(i));
            if (!mw) continue;
            if (mw == m_cfg.innerMainWindow) {
                sizeList.append(splitterSizes.value(i));
                continue;
            }

            QString side = (i < hostIndex) ? QStringLiteral("left")
                                           : QStringLiteral("right");
            QStringList names;
            for (auto* dock : mw->findChildren<QDockWidget*>()) {
                if (m_cfg.dockWidgets->value(dock->objectName()) == dock)
                    names << dock->objectName();
            }
            if (!names.isEmpty()) {
                // An empty column awaiting deleteLater() has no metadata
                // and must not shift every subsequent pane's saved width.
                sizeList.append(splitterSizes.value(i));
                edgeMeta << (side + QLatin1Char(':') + names.join(QLatin1Char('|')));
                QByteArray state = maximize ? maximize->preMaximizeWindowState(mw) : QByteArray{};
                if (state.isEmpty()) state = mw->saveState(kDockStateVersion);
                settings.setValue(QString::number(edgeIdx), state);
                ++edgeIdx;
            }
        }
        settings.endGroup();

        settings.setValue("edgeSplitterSizes", sizeList);
    }

    // Use the override if provided (e.g. pre-maximize dock state),
    // otherwise capture the current state from the inner QMainWindow.
    QByteArray state = dockStateOverride.isEmpty()
        ? m_cfg.innerMainWindow->saveState(kDockStateVersion)
        : dockStateOverride;
    settings.setValue("dockState", state);
    settings.setValue("edgeColumns", edgeMeta);

    // ── Save per-dock floating geometry ──────────────────────────────
    settings.beginGroup("floatingDocks");
    settings.remove("");
    for (auto it = m_cfg.dockWidgets->cbegin(); it != m_cfg.dockWidgets->cend(); ++it) {
        QDockWidget* dock = it.value();
        // Even a temporarily hidden floating window retains its geometry.
        if (dock && dock->isFloating()) {
            settings.setValue(dock->objectName() + "/geometry",
                              dock->saveGeometry());
        }
    }
    settings.endGroup();

    // ── Save list of intentionally-closed docks ──────────────────────
    // When saving with a dockStateOverride (e.g. panel was maximized),
    // all docks appear hidden but most were open before maximize.
    // In that case the caller supplies the pre-maximize closed list too.
    //
    // isHidden() records explicit closes even on a hidden Timeline page.
    // isVisible() would mark every dock closed when an ancestor is hidden.
    if (dockStateOverride.isEmpty()) {
        for (auto it = m_cfg.dockWidgets->cbegin(); it != m_cfg.dockWidgets->cend(); ++it) {
            if (it.value() && it.value()->isHidden())
                closedDocks << it.key();
        }
    }
    settings.setValue("closedDocks", closedDocks);

    spdlog::info("TimelineWorkspace dock layout saved (v{}, {} bytes, {} edge cols, {} closed, override={})",
                 kDockStateVersion, state.size(), edgeMeta.size(), closedDocks.size(),
                 dockStateOverride.isEmpty() ? "no" : "yes");
}

// ─────────────────────────────────────────────────────────────────────
// restore
// ─────────────────────────────────────────────────────────────────────
bool DockLayoutManager::restore(QSettings& settings)
{
    if (!m_cfg.innerMainWindow) return false;

    QByteArray state = studio2::layouts::dockBytes(settings.value("dockState").toByteArray());
    if (state.isEmpty()) {
        spdlog::warn("No saved dock layout found");
        return false;
    }

    QStringList edgeMeta = settings.value("edgeColumns").toStringList();

    QList<QByteArray> edgeColStates;
    settings.beginGroup("edgeColumnStates");
    for (int i = 0; i < edgeMeta.size(); ++i)
        edgeColStates.append(studio2::layouts::dockBytes(settings.value(QString::number(i)).toByteArray()));
    settings.endGroup();

    QList<int> savedSplitterSizes;
    QVariantList sizeList = settings.value("edgeSplitterSizes").toList();
    for (const QVariant& v : sizeList)
        savedSplitterSizes.append(v.toInt());

    QMap<QString, QByteArray> floatingGeo;
    settings.beginGroup("floatingDocks");
    for (const QString& key : settings.childGroups()) {
        QByteArray geo = settings.value(key + "/geometry").toByteArray();
        if (!geo.isEmpty())
            floatingGeo.insert(key, geo);
    }
    settings.endGroup();

    QStringList closedDocks = settings.value("closedDocks").toStringList();

    auto* host = m_cfg.hostWidget;
    spdlog::info("restoreDockLayout: {} bytes, {} edge cols, widget visible={}, size={}x{}",
                 state.size(), edgeMeta.size(),
                 host ? host->isVisible() : false,
                 host ? host->width() : 0,
                 host ? host->height() : 0);

    // A newer selection supersedes any pending restore, including callbacks
    // already posted by a prior showEvent.
    clearPendingState();
    if (!readyForRestore(host)) {
        spdlog::info("Deferring dock layout restore until widget is visible");
        m_pendingDockState      = state;
        m_pendingEdgeColumns    = edgeMeta;
        m_pendingEdgeColStates  = edgeColStates;
        m_pendingSplitterSizes  = savedSplitterSizes;
        m_pendingFloatingGeo    = floatingGeo;
        m_pendingClosedDocks    = closedDocks;
        // A visible host can still be too small during a rail/page change.
        // It may only get a resize, without another showEvent.
        if (host) host->installEventFilter(this);
        return true;
    }

    return applyState(state, edgeMeta, edgeColStates, savedSplitterSizes, floatingGeo, closedDocks);
}

// ─────────────────────────────────────────────────────────────────────
// clearPendingState
// ─────────────────────────────────────────────────────────────────────
void DockLayoutManager::clearPendingState()
{
    m_restoreTimer.stop();
    if (hasPendingState() && m_cfg.hostWidget)
        m_cfg.hostWidget->removeEventFilter(this);
    m_pendingDockState.clear();
    m_pendingEdgeColumns.clear();
    m_pendingEdgeColStates.clear();
    m_pendingSplitterSizes.clear();
    m_pendingFloatingGeo.clear();
    m_pendingClosedDocks.clear();
}

bool DockLayoutManager::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_cfg.hostWidget && event->type() == QEvent::Resize &&
        readyForRestore(m_cfg.hostWidget))
        applyPendingState();
    return false;
}

// ─────────────────────────────────────────────────────────────────────
// applyPendingState  (called from host showEvent)
// ─────────────────────────────────────────────────────────────────────
bool DockLayoutManager::applyPendingState()
{
    if (!hasPendingState() || !m_cfg.hostWidget) return false;
    // Coalesce show/resize requests. A save or another selection can stop
    // this timer synchronously before any dock geometry is changed.
    if (!m_restoreTimer.isActive()) m_restoreTimer.start(0);
    return true;
}

bool DockLayoutManager::applyPendingStateNow()
{
    auto* host = m_cfg.hostWidget;
    if (!hasPendingState() || !readyForRestore(host)) return false;

    QByteArray state               = m_pendingDockState;
    QStringList edgeMeta           = m_pendingEdgeColumns;
    QList<QByteArray> edgeStates   = m_pendingEdgeColStates;
    QList<int> splitterSizes       = m_pendingSplitterSizes;
    QMap<QString, QByteArray> fGeo = m_pendingFloatingGeo;
    QStringList closedDocks        = m_pendingClosedDocks;

    clearPendingState();
    spdlog::info("Applying deferred dock state ({} bytes, size={}x{})",
                 state.size(), host->width(), host->height());
    const bool updatesEnabled = host->updatesEnabled();
    if (updatesEnabled) host->setUpdatesEnabled(false);
    const bool ok = applyState(state, edgeMeta, edgeStates, splitterSizes, fGeo, closedDocks);
    if (!updatesEnabled) return ok;
    host->setUpdatesEnabled(true);
    host->update();

    // Reparenting during restore can strand a dock and its descendants with
    // updates disabled. Re-enable them even if they now live in an edge column.
    if (m_cfg.dockWidgets) {
        for (QDockWidget* dock : *m_cfg.dockWidgets) {
            if (!dock) continue;
            dock->setUpdatesEnabled(true);
            const auto descendants = dock->findChildren<QWidget*>();
            for (QWidget* w : descendants) {
                if (!w->updatesEnabled()) w->setUpdatesEnabled(true);
            }
            dock->update();
        }
    }
    return ok;
}

// ─────────────────────────────────────────────────────────────────────
// applyState  (private — the main restore logic)
// ─────────────────────────────────────────────────────────────────────
bool DockLayoutManager::applyState(const QByteArray& state,
                                    const QStringList& edgeColumnMeta,
                                    const QList<QByteArray>& edgeColStates,
                                    const QList<int>& savedSplitterSizes,
                                    const QMap<QString, QByteArray>& floatingGeo,
                                    const QStringList& closedDocks)
{
    if (!m_cfg.innerMainWindow || state.isEmpty()) return false;

    studio2::DockRestore batch;
    QElapsedTimer restoreClock;
    restoreClock.start();
    auto host=m_cfg.hostWidget;
    bool painting=host && host->updatesEnabled();
    if(painting) host->setUpdatesEnabled(false);
    auto resume=qScopeGuard([&] {
        if(painting) host->setUpdatesEnabled(true);
        spdlog::info("Dock restore took {} ms",restoreClock.elapsed());
    });
    if(studio2::initial::finish(m_cfg.edgeSplitter,m_cfg.innerMainWindow,*m_cfg.dockWidgets,
        state,edgeColumnMeta,edgeColStates,savedSplitterSizes,closedDocks) && floatingGeo.isEmpty()) {
        m_closedDockNames.clear();
        for(const auto &name:closedDocks) if(m_cfg.dockWidgets->contains(name)) m_closedDockNames.insert(name);
        return true;
    }
    m_closedDockNames.clear();
    for (const auto& name : closedDocks)
        if (m_cfg.dockWidgets->contains(name)) m_closedDockNames.insert(name);

    auto* sb = m_cfg.innerMainWindow->statusBar();
    if (sb) sb->hide();

    // ── Step 1: Destroy old edge columns ─────────────────────────────
    QList<QMainWindow*> oldEdgeCols;
    if (m_cfg.edgeSplitter) {
        for (int i = 0; i < m_cfg.edgeSplitter->count(); ++i) {
            auto* mw = qobject_cast<QMainWindow*>(m_cfg.edgeSplitter->widget(i));
            if (mw && mw != m_cfg.innerMainWindow)
                oldEdgeCols.append(mw);
        }
        for (auto* mw : oldEdgeCols) {
            for (auto* dock : mw->findChildren<QDockWidget*>()) {
                if (m_cfg.dockWidgets->value(dock->objectName()) != dock) continue;
                if (dock->isFloating()) dock->setFloating(false);
                mw->removeDockWidget(dock);
                dock->hide();
            }
            mw->hide();
            mw->setParent(nullptr);
        }
    }

    // ── Step 2: Parse edge column metadata and create empty shells ───
    struct EdgeColInfo {
        QMainWindow* mw;
        QList<QDockWidget*> docks;
        int stateIdx;
    };
    QList<EdgeColInfo> edgeColInfos;
    QSet<QString> edgeDockNames;

    for (int edgeIdx = 0; m_cfg.edgeSplitter && edgeIdx < edgeColumnMeta.size(); ++edgeIdx) {
        const auto& entry = edgeColumnMeta[edgeIdx];
        int colonPos = entry.indexOf(QLatin1Char(':'));
        if (colonPos < 0) continue;
        bool isLeft = (entry.left(colonPos) == QLatin1String("left"));
        if (!isLeft && entry.left(colonPos) != QLatin1String("right")) continue;
        QStringList dockNames = entry.mid(colonPos + 1)
                                     .split(QLatin1Char('|'), Qt::SkipEmptyParts);
        if (dockNames.isEmpty()) continue;

        QList<QDockWidget*> docks;
        for (const QString& name : dockNames) {
            auto it = m_cfg.dockWidgets->find(name);
            if (it != m_cfg.dockWidgets->end() && it.value() && !edgeDockNames.contains(name)) {
                docks.append(it.value());
                edgeDockNames.insert(name);
            }
        }
        if (docks.isEmpty()) continue;

        auto* edgeMW = new QMainWindow(m_cfg.edgeSplitter);
        edgeMW->setObjectName(QStringLiteral("EdgeColumn"));
        edgeMW->setWindowFlags(Qt::Widget);
        edgeMW->setDockNestingEnabled(true);
        edgeMW->setAnimated(false);
        edgeMW->setMinimumWidth(150);
        edgeMW->setTabPosition(Qt::TopDockWidgetArea, QTabWidget::North);
        edgeMW->setTabPosition(Qt::BottomDockWidgetArea, QTabWidget::North);
        edgeMW->setTabPosition(Qt::LeftDockWidgetArea, QTabWidget::North);
        edgeMW->setTabPosition(Qt::RightDockWidgetArea, QTabWidget::North);
        edgeMW->setDockOptions(
            QMainWindow::AllowNestedDocks | QMainWindow::AllowTabbedDocks |
            QMainWindow::GroupedDragging);

        auto* placeholder = new QWidget(edgeMW);
        placeholder->setMaximumSize(0, 0);
        edgeMW->setCentralWidget(placeholder);

        edgeMW->setCorner(Qt::TopLeftCorner, Qt::TopDockWidgetArea);
        edgeMW->setCorner(Qt::TopRightCorner, Qt::TopDockWidgetArea);
        edgeMW->setCorner(Qt::BottomLeftCorner, Qt::BottomDockWidgetArea);
        edgeMW->setCorner(Qt::BottomRightCorner, Qt::BottomDockWidgetArea);

        auto* edgeSb = edgeMW->statusBar();
        if (edgeSb) edgeSb->hide();

        int hostIndex = m_cfg.edgeSplitter->indexOf(m_cfg.innerMainWindow);
        if (isLeft)
            m_cfg.edgeSplitter->insertWidget(hostIndex, edgeMW);
        else
            // Metadata and sizes are both in left-to-right splitter order.
            // Inserting each column beside the host reverses the right side.
            m_cfg.edgeSplitter->addWidget(edgeMW);

        edgeMW->show();

        edgeColInfos.append({edgeMW, docks, edgeIdx});
    }

    // ── Step 3: Restore ownership before measuring either host ────────
    // restoreState() looks up docks under the QMainWindow being restored.
    // A dock left under the outer workspace is invisible to that lookup,
    // and showing it later would put it on top of the new layout.
    spdlog::debug("Dock hosts prepared at {} ms",restoreClock.elapsed());
    auto* inner = m_cfg.innerMainWindow;
    for (auto it = m_cfg.dockWidgets->cbegin(); it != m_cfg.dockWidgets->cend(); ++it) {
        QDockWidget* dock = it.value();
        if (!dock) continue;
        const bool hosted = isHostedBy(dock, inner);
        if (edgeDockNames.contains(it.key())) {
            if (hosted) {
                if (dock->isFloating()) dock->setFloating(false);
                inner->removeDockWidget(dock);
                dock->hide();
            }
        } else if (!hosted) {
            inner->addDockWidget(Qt::TopDockWidgetArea, dock);
        }
    }

    for(auto &info:edgeColInfos)
        for(auto *dock:info.docks)
        {
            const auto start=restoreClock.elapsed();
            info.mw->addDockWidget(Qt::TopDockWidgetArea,dock);
            spdlog::info("Dock attach {} took {} ms",dock->objectName().toStdString(),restoreClock.elapsed()-start);
        }
    for(auto *old:oldEdgeCols) {
        // Unexpected UI extensions must survive a restore too.
        for(auto *dock:old->findChildren<QDockWidget*>())
            if(m_cfg.dockWidgets->value(dock->objectName())==dock)
                inner->addDockWidget(Qt::TopDockWidgetArea,dock);
        delete old;
    }
    // ── Step 4: Apply splitter sizes ─────────────────────────────────
    if (m_cfg.hostWidget && m_cfg.hostWidget->layout())
        m_cfg.hostWidget->layout()->activate();
    if (m_cfg.edgeSplitter) m_cfg.edgeSplitter->refresh();
    if (m_cfg.edgeSplitter && !savedSplitterSizes.isEmpty()
        && savedSplitterSizes.size() == m_cfg.edgeSplitter->count()) {
        m_cfg.edgeSplitter->setSizes(savedSplitterSizes);
    } else if (m_cfg.edgeSplitter && m_cfg.edgeSplitter->count() > 1) {
        int totalW = m_cfg.edgeSplitter->width();
        int colW = std::max(200, totalW / 5);
        QList<int> sizes;
        for (int i = 0; i < m_cfg.edgeSplitter->count(); ++i) {
            if (m_cfg.edgeSplitter->widget(i) == m_cfg.innerMainWindow)
                sizes.append(totalW - colW * (m_cfg.edgeSplitter->count() - 1));
            else
                sizes.append(colW);
        }
        m_cfg.edgeSplitter->setSizes(sizes);
    }

    if (m_cfg.edgeSplitter)
        m_cfg.edgeSplitter->updateGeometry();
    m_cfg.innerMainWindow->updateGeometry();
    // A6: replaced full processEvents() with a targeted flush of only
    // QEvent::LayoutRequest events.  The previous call re-entered the
    // event loop and could process resize / paint / deferred-delete
    // events mid-layout, which contributed to the dock-animation crash
    // class.  This narrower flush still propagates the splitter sizes
    // but does not run user code from arbitrary other event handlers.
    spdlog::info("Dock geometry prepared at {} ms",restoreClock.elapsed());
    QApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
    spdlog::info("Dock layout requests flushed at {} ms",restoreClock.elapsed());

    // ── Step 5: Restore inner MW dock layout ─────────────────────────
    const bool ok = restoreWindowState(inner, state);

    if (ok)
        spdlog::info("TimelineWorkspace dock layout restored (size={}x{})",
                     m_cfg.innerMainWindow->width(), m_cfg.innerMainWindow->height());
    else
        spdlog::warn("Failed to restore dock layout ({} bytes, all versions tried)",
                     state.size());

    // ── Step 6: Move docks into edge columns and restore their state ─
    for (auto& info : edgeColInfos) {
        for (auto* dock : info.docks) {
            dock->setVisible(!m_closedDockNames.contains(dock->objectName()));
        }

        bool edgeRestored = false;
        if (info.stateIdx < edgeColStates.size()
            && !edgeColStates[info.stateIdx].isEmpty()) {
            edgeRestored = restoreWindowState(info.mw, edgeColStates[info.stateIdx]);
        }
        if (!edgeRestored && info.docks.size() > 1) {
            for (int d = 1; d < info.docks.size(); ++d)
                info.mw->tabifyDockWidget(info.docks.first(), info.docks[d]);
        }

        if (m_cfg.installEdgeGuard)
            m_cfg.installEdgeGuard(info.mw);
    }

    // ── Step 7: Re-apply splitter sizes ──────────────────────────────
    if (m_cfg.edgeSplitter && !savedSplitterSizes.isEmpty()
        && savedSplitterSizes.size() == m_cfg.edgeSplitter->count()) {
        m_cfg.edgeSplitter->setSizes(savedSplitterSizes);
    }

    // ── Ensure non-closed docks are visible ──────────────────────────
    // Safety: if closedDocks contains ALL known docks, something went
    // wrong during save (e.g. host was hidden so every dock reported
    // isVisible()==false).  Ignore the closed list in that case so the
    // layout doesn't appear maximized with all panels invisible.
    if (!m_closedDockNames.isEmpty() &&
        m_closedDockNames.size() >= m_cfg.dockWidgets->size()) {
        spdlog::warn("restoreDockLayout: ALL {} docks in closedDocks "
                     "— ignoring closedDocks (likely corrupt save)",
                     m_closedDockNames.size());
        m_closedDockNames.clear();
    }
    for (auto it = m_cfg.dockWidgets->cbegin(); it != m_cfg.dockWidgets->cend(); ++it) {
        QDockWidget* dock = it.value();
        if (!dock) continue;
        if (m_closedDockNames.contains(it.key()))
            dock->hide();
        else if (dock->isHidden())
            dock->show();
    }

    // ── Restore per-dock floating geometry ────────────────────────────
    for (auto it = floatingGeo.cbegin(); it != floatingGeo.cend(); ++it) {
        auto dockIt = m_cfg.dockWidgets->find(it.key());
        if (dockIt != m_cfg.dockWidgets->end() && dockIt.value()
            && dockIt.value()->isFloating()) {
            dockIt.value()->restoreGeometry(it.value());
        }
    }

    return ok;
}

} // namespace rt
