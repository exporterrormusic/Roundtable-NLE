/*
 * DockEdgeDragWatcher.cpp — extracted from DockBehavior.cpp.
 *
 * Detects floating docks near workspace edges and manages drop zones
 * (edge column creation, inner-split, tab-with).
 */

#include "panels/timeline/DockBehavior.h"


#include "widgets/DockTitleBar.h"

#include <QDockWidget>
#include <QMainWindow>
#include <QSplitter>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QCursor>
#include <algorithm>
#include <climits>

// ═════════════════════════════════════════════════════════════════════════════
//  DockEdgeDragWatcher
// ═════════════════════════════════════════════════════════════════════════════

DockEdgeDragWatcher::DockEdgeDragWatcher(QMainWindow* host, QSplitter* edgeSplitter,
                                         QObject* parent)
    : QObject(parent), m_host(host), m_splitter(edgeSplitter)
{
    m_overlay = new DockEdgeOverlay(edgeSplitter);
    m_pollTimer = new QTimer(this);
    m_pollTimer->setInterval(30);
    connect(m_pollTimer, &QTimer::timeout, this, [this]() { poll(); });
    QApplication::instance()->installEventFilter(this);
}

void DockEdgeDragWatcher::beginExternalDrag(QDockWidget* dock)
{
    if (!dock) return;
    if (m_draggedDock || m_committing) endTracking();
    m_draggedDock = dock;
    m_allowedAreas = dock->allowedAreas();
    m_dragConfirmed = true;
    m_externalDrag = true;
    m_dragOffset = dock->pos() - QCursor::pos();
    dock->setAllowedAreas(Qt::NoDockWidgetArea);
    m_pollTimer->start();
}

bool DockEdgeDragWatcher::eventFilter(QObject* watched, QEvent* event)
{
    switch (event->type()) {
    case QEvent::MouseButtonPress: {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() != Qt::LeftButton || m_pollTimer->isActive()) break;
        // Only an actual dock title press propagated to QDockWidget starts
        // native dragging. Document tabs and controls in the panel do not.
        auto* dock = qobject_cast<QDockWidget*>(watched);
        if (!dock || !qobject_cast<rt::DockTitleBar*>(dock->titleBarWidget()) ||
            !dock->titleBarWidget()->geometry().contains(me->position().toPoint())) break;
        QWidget* owner = dock;
        while (owner && owner != m_splitter) owner = owner->parentWidget();
        if (!owner) break;
        if (m_committing) endTracking();
        m_initialCursorPos = me->globalPosition().toPoint();
        m_draggedDock = dock;
        m_allowedAreas = dock->allowedAreas();
        m_pollTimer->start();
        break;
    }
    case QEvent::MouseButtonRelease: {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton && m_pollTimer->isActive())
            finishDrag(me->globalPosition().toPoint());
        break;
    }
    case QEvent::ApplicationDeactivate:
        if (m_pollTimer->isActive() || m_committing) cancelTracking();
        break;
    case QEvent::KeyPress:
        if (static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape &&
            (m_pollTimer->isActive() || m_committing)) cancelTracking();
        break;
    default:
        break;
    }
    return false;
}

void DockEdgeDragWatcher::cancelTracking()
{
    endTracking();
    for (auto* guard : m_splitter->findChildren<EdgeColumnGuard*>())
        guard->cancelPending();
    emit trackingCancelled();
}

void DockEdgeDragWatcher::endTracking()
{
    ++m_generation;
    m_pollTimer->stop();
    m_overlay->hideOverlay();
    const auto dock = m_draggedDock;
    m_activeEdge = Edge::None;
    m_dropMode = DropMode::None;
    m_dropTarget = nullptr;
    m_draggedDock = nullptr;
    m_dragConfirmed = false;
    m_externalDrag = false;
    m_committing = false;
    if (dock) {
        dock->setProperty("_rt_edgeDrop", QVariant());
        if (dock->allowedAreas() != m_allowedAreas)
            dock->setAllowedAreas(m_allowedAreas);
    }
}

void DockEdgeDragWatcher::poll()
{
    const QPoint cursor = QCursor::pos();
    if (!(QApplication::mouseButtons() & Qt::LeftButton)) {
        finishDrag(cursor);
        return;
    }
    // Keep the drag bound to the pressed dock even if another floating
    // window intersects the pointer. Qt moves native title drags itself.
    if (!m_draggedDock) { endTracking(); return; }
    if (m_externalDrag && m_draggedDock->isFloating()) {
        const QPoint pos = cursor + m_dragOffset;
        if (m_draggedDock->pos() != pos) m_draggedDock->move(pos);
    }
    if (!m_dragConfirmed && m_draggedDock->isFloating() &&
        (cursor - m_initialCursorPos).manhattanLength() > 30)
        m_dragConfirmed = true;
    if (m_dragConfirmed) updateEdgeHighlight(cursor);
}

void DockEdgeDragWatcher::finishDrag(QPoint globalPos)
{
    if (m_committing) return;
    if (!m_draggedDock || !m_dragConfirmed) { endTracking(); return; }
    updateEdgeHighlight(globalPos);
    if (m_dropMode == DropMode::None) { endTracking(); return; }

    m_pollTimer->stop();
    m_overlay->hideOverlay();
    m_committing = true;
    m_draggedDock->setProperty("_rt_edgeDrop", true);
    // Defer until Qt has finished its native mouse release. A workspace
    // switch or a new drag may invalidate this result before delivery.
    QTimer::singleShot(0, this, [this, generation = m_generation] {
        if (generation == m_generation && m_committing) commitDrop();
    });
}

void DockEdgeDragWatcher::commitDrop()
{
    const auto dock = m_draggedDock;
    const auto target = m_dropTarget;
    const auto mode = m_dropMode;
    const auto edge = m_activeEdge;
    const int previewWidth = m_previewWidth;
    endTracking();
    if (!dock || !m_host || (mode != DropMode::NewColumn && mode != DropMode::EmptyColumn && !target))
        return;
    if (target && (target == dock || target->isFloating() || !target->isVisible())) return;
    if (edge == Edge::None)
        commitInnerDrop(dock, target, mode);
    else
        commitEdgeDrop(dock, target, mode, edge == Edge::Left, previewWidth);
}

QMainWindow* DockEdgeDragWatcher::findEdgeColumn(bool isLeft) const
{
    int hostIndex = m_splitter->indexOf(m_host);
    if (isLeft && hostIndex > 0) {
        auto* w = qobject_cast<QMainWindow*>(m_splitter->widget(0));
        if (w && w != m_host && w->isVisible()) return w;
    } else if (!isLeft && hostIndex >= 0 && hostIndex < m_splitter->count() - 1) {
        auto* w = qobject_cast<QMainWindow*>(
            m_splitter->widget(m_splitter->count() - 1));
        if (w && w != m_host && w->isVisible()) return w;
    }
    return nullptr;
}

QRect DockEdgeDragWatcher::computeColumnDropZone(QMainWindow* edgeCol, QPoint globalCursor)
{
    QRect colGeoInSplitter = edgeCol->geometry();
    QList<QDockWidget*> docks;
    for (auto* d : edgeCol->findChildren<QDockWidget*>()) {
        if (!d->isFloating() && d->isVisible() && d != m_draggedDock)
            docks.append(d);
    }
    if (docks.isEmpty()) {
        m_dropMode = DropMode::EmptyColumn;
        m_dropTarget = nullptr;
        return colGeoInSplitter;
    }
    QDockWidget* hoveredDock = nullptr;
    for (auto* d : docks) {
        QPoint dockTL = d->mapToGlobal(QPoint(0, 0));
        QRect dockGlobal(dockTL, d->size());
        if (dockGlobal.adjusted(0, -4, 0, 4).contains(globalCursor)) {
            hoveredDock = d;
            break;
        }
    }
    if (!hoveredDock) {
        int minDist = INT_MAX;
        for (auto* d : docks) {
            QPoint dockTL = d->mapToGlobal(QPoint(0, 0));
            int cy = dockTL.y() + d->height() / 2;
            int dist = std::abs(globalCursor.y() - cy);
            if (dist < minDist) { minDist = dist; hoveredDock = d; }
        }
    }
    if (!hoveredDock) {
        m_dropMode = DropMode::TabWith;
        m_dropTarget = docks.first();
        return colGeoInSplitter;
    }
    QPoint dockGlobalTL = hoveredDock->mapToGlobal(QPoint(0, 0));
    QPoint dockInSplitter = m_splitter->mapFromGlobal(dockGlobalTL);
    int dockH = hoveredDock->height();
    int localY = globalCursor.y() - dockGlobalTL.y();
    double yFrac = static_cast<double>(localY) / std::max(1, dockH);
    int colX = colGeoInSplitter.x();
    int colW = colGeoInSplitter.width();
    if (yFrac < 0.25) {
        m_dropMode = DropMode::SplitAbove;
        m_dropTarget = hoveredDock;
        int stripH = std::max(24, dockH / 4);
        return QRect(colX, dockInSplitter.y(), colW, stripH);
    } else if (yFrac > 0.75) {
        m_dropMode = DropMode::SplitBelow;
        m_dropTarget = hoveredDock;
        int stripH = std::max(24, dockH / 4);
        return QRect(colX, dockInSplitter.y() + dockH - stripH, colW, stripH);
    } else {
        m_dropMode = DropMode::TabWith;
        m_dropTarget = hoveredDock;
        return QRect(colX, dockInSplitter.y(), colW, dockH);
    }
}

void DockEdgeDragWatcher::updateEdgeHighlight(QPoint globalPos)
{
    // Resolve exactly one destination before changing the overlay. Hiding
    // on every inner hover would unmap and show its native window each poll.
    m_activeEdge = Edge::None;
    m_dropTarget = nullptr;
    m_dropMode = DropMode::None;
    const QPoint cursor = m_splitter->mapFromGlobal(globalPos);
    const QRect bounds = m_splitter->rect();
    QRect zone;
    if (bounds.adjusted(0, -20, 0, 20).contains(cursor)) {
        auto* left = findEdgeColumn(true);
        auto* right = findEdgeColumn(false);
        const int trigger = std::max(48, bounds.width() / 30);
        if (cursor.x() < (left ? left->geometry().right() + 1 : trigger))
            m_activeEdge = Edge::Left;
        else if (cursor.x() >= (right ? right->geometry().left() : bounds.width() - trigger))
            m_activeEdge = Edge::Right;

        if (m_activeEdge == Edge::None) {
            zone = computeInnerDropZone(globalPos);
        } else {
            const bool isLeft = m_activeEdge == Edge::Left;
            auto* column = isLeft ? left : right;
            m_previewWidth = std::max(200, column ? column->width() : bounds.width() / 5);
            constexpr int kNewColStrip = 40;
            if (column && (isLeft ? cursor.x() >= kNewColStrip
                                  : cursor.x() < bounds.width() - kNewColStrip)) {
                zone = computeColumnDropZone(column, globalPos);
            } else {
                m_dropMode = DropMode::NewColumn;
                zone = QRect(isLeft ? 0 : bounds.width() - m_previewWidth, 0,
                             m_previewWidth, bounds.height());
            }
        }
    }
    if (m_draggedDock) {
        const auto areas = m_externalDrag || !zone.isEmpty()
                         ? Qt::DockWidgetAreas(Qt::NoDockWidgetArea) : m_allowedAreas;
        if (m_draggedDock->allowedAreas() != areas)
            m_draggedDock->setAllowedAreas(areas);
    }
    if (zone.isEmpty())
        m_overlay->hideOverlay();
    else
        m_overlay->showZone(zone, m_dropMode == DropMode::TabWith);
}

QRect DockEdgeDragWatcher::computeInnerDropZone(QPoint globalCursor)
{
    QDockWidget* hoveredDock = nullptr;
    for (int i = 0; i < m_splitter->count(); ++i) {
        auto* mw = qobject_cast<QMainWindow*>(m_splitter->widget(i));
        if (!mw) continue;
        for (auto* d : mw->findChildren<QDockWidget*>()) {
            if (d->isFloating() || !d->isVisible() || d == m_draggedDock) continue;
            QPoint tl = d->mapToGlobal(QPoint(0, 0));
            QRect globalRect(tl, d->size());
            if (globalRect.contains(globalCursor)) { hoveredDock = d; break; }
        }
        if (hoveredDock) break;
    }
    if (!hoveredDock) return {};
    QPoint dockTL = hoveredDock->mapToGlobal(QPoint(0, 0));
    int localX = globalCursor.x() - dockTL.x();
    int localY = globalCursor.y() - dockTL.y();
    int dockW  = hoveredDock->width();
    int dockH  = hoveredDock->height();
    double xFrac = static_cast<double>(localX) / std::max(1, dockW);
    double yFrac = static_cast<double>(localY) / std::max(1, dockH);
    QPoint dockInSplitter = m_splitter->mapFromGlobal(dockTL);
    DropMode mode;
    QRect zone;
    if (yFrac < 0.25) {
        mode = DropMode::SplitAbove;
        int stripH = std::max(24, dockH / 4);
        zone = QRect(dockInSplitter.x(), dockInSplitter.y(), dockW, stripH);
    } else if (yFrac > 0.75) {
        mode = DropMode::SplitBelow;
        int stripH = std::max(24, dockH / 4);
        zone = QRect(dockInSplitter.x(), dockInSplitter.y() + dockH - stripH, dockW, stripH);
    } else if (xFrac < 0.25) {
        mode = DropMode::SplitLeft;
        int stripW = std::max(24, dockW / 4);
        zone = QRect(dockInSplitter.x(), dockInSplitter.y(), stripW, dockH);
    } else if (xFrac > 0.75) {
        mode = DropMode::SplitRight;
        int stripW = std::max(24, dockW / 4);
        zone = QRect(dockInSplitter.x() + dockW - stripW, dockInSplitter.y(), stripW, dockH);
    } else {
        mode = DropMode::TabWith;
        zone = QRect(dockInSplitter.x(), dockInSplitter.y(), dockW, dockH);
    }
    m_dropTarget = hoveredDock;
    m_dropMode = mode;
    return zone;
}

void DockEdgeDragWatcher::commitEdgeDrop(QDockWidget* dock, QDockWidget* dropTarget,
                                         DropMode dropMode, bool isLeft, int savedPreviewWidth)
{
    auto* host = m_host.data();
    auto* splitter = m_splitter;
    if (dropMode != DropMode::NewColumn) {
        auto* existingEdge = findEdgeColumn(isLeft);
        if (!existingEdge || (dropTarget && dropTarget->parentWidget() != existingEdge)) return;
        if (!dock->isFloating()) {
            QMainWindow* currentMW = nullptr;
            QWidget* p = dock->parentWidget();
            while (p) {
                if (auto* mw = qobject_cast<QMainWindow*>(p)) { currentMW = mw; break; }
                p = p->parentWidget();
            }
            if (currentMW && currentMW != existingEdge)
                currentMW->removeDockWidget(dock);
        }
        if (dropTarget && dropMode == DropMode::TabWith) {
            existingEdge->tabifyDockWidget(dropTarget, dock);
        } else if (dropTarget && dropMode == DropMode::SplitAbove) {
            existingEdge->removeDockWidget(dropTarget);
            existingEdge->addDockWidget(Qt::TopDockWidgetArea, dock);
            existingEdge->addDockWidget(Qt::BottomDockWidgetArea, dropTarget);
            dropTarget->show();
        } else if (dropTarget && dropMode == DropMode::SplitBelow) {
            existingEdge->addDockWidget(Qt::BottomDockWidgetArea, dock);
        } else {
            existingEdge->addDockWidget(Qt::TopDockWidgetArea, dock);
        }
        dock->setFloating(false);
        dock->show();
        dock->raise();
        auto* guard = EdgeColumnGuard::forColumn(existingEdge);
        if (!guard) guard = new EdgeColumnGuard(existingEdge, host);
        guard->watchDock(dock);
        return;
    }

    // No existing edge column — create one.
    if (!dock->isFloating()) dock->setFloating(true);
    auto* edgeMW = new QMainWindow(splitter);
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
    if (isLeft) splitter->insertWidget(0, edgeMW);
    else        splitter->addWidget(edgeMW);
    int totalW = splitter->width();
    int colW   = std::max(200, savedPreviewWidth);
    QList<int> sizes;
    for (int i = 0; i < splitter->count(); ++i) {
        if (splitter->widget(i) == host)
            sizes.append(totalW - colW * (splitter->count() - 1));
        else
            sizes.append(colW);
    }
    splitter->setSizes(sizes);
    edgeMW->show();
    edgeMW->addDockWidget(Qt::TopDockWidgetArea, dock);
    dock->setFloating(false);
    dock->show();
    dock->raise();
    auto* guard = new EdgeColumnGuard(edgeMW, host);
    guard->watchDock(dock);
}

void DockEdgeDragWatcher::commitInnerDrop(QDockWidget* dock, QDockWidget* target, DropMode mode)
{
    auto* host = m_host.data();
    QMainWindow* targetMW = nullptr;
    QWidget* p = target->parentWidget();
    while (p) {
        if (auto* mw = qobject_cast<QMainWindow*>(p)) { targetMW = mw; break; }
        p = p->parentWidget();
    }
    if (!targetMW) targetMW = host;
    if (!dock->isFloating()) {
        QMainWindow* currentMW = nullptr;
        QWidget* p2 = dock->parentWidget();
        while (p2) {
            if (auto* mw = qobject_cast<QMainWindow*>(p2)) { currentMW = mw; break; }
            p2 = p2->parentWidget();
        }
        if (currentMW && currentMW != targetMW)
            currentMW->removeDockWidget(dock);
    }
    switch (mode) {
    case DropMode::SplitAbove:
        targetMW->tabifyDockWidget(target, dock);
        targetMW->splitDockWidget(dock, target, Qt::Vertical);
        break;
    case DropMode::SplitBelow:
        targetMW->splitDockWidget(target, dock, Qt::Vertical);
        break;
    case DropMode::SplitLeft:
        targetMW->tabifyDockWidget(target, dock);
        targetMW->splitDockWidget(dock, target, Qt::Horizontal);
        break;
    case DropMode::SplitRight:
        targetMW->splitDockWidget(target, dock, Qt::Horizontal);
        break;
    case DropMode::TabWith:
        targetMW->tabifyDockWidget(target, dock);
        break;
    default:
        targetMW->addDockWidget(Qt::TopDockWidgetArea, dock);
        break;
    }
    dock->setFloating(false);
    dock->show();
    dock->raise();
    if (targetMW != host) {
        auto* guard = EdgeColumnGuard::forColumn(targetMW);
        if (guard) guard->watchDock(dock);
    }
}

// ═════════════════════════════════════════════════════════════════════════════
