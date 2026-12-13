/*
 * EdgeColumnGuard.cpp — extracted from DockBehavior.cpp.
 *
 * Auto-cleanup for edge-column QMainWindows — watches docks for
 * float events and hides empty edge columns.
 */

#include "panels/timeline/DockBehavior.h"

#include <QDockWidget>
#include <QMainWindow>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QApplication>

// ═════════════════════════════════════════════════════════════════════════════
//  EdgeColumnGuard
// ═════════════════════════════════════════════════════════════════════════════

EdgeColumnGuard::EdgeColumnGuard(QMainWindow* edgeCol, QMainWindow* host)
    : QObject(edgeCol)
    , m_edgeCol(edgeCol)
    , m_host(host)
{
    setObjectName(QStringLiteral("_rt_EdgeColumnGuard"));
}

EdgeColumnGuard* EdgeColumnGuard::forColumn(QMainWindow* edgeCol)
{
    auto* obj = edgeCol->findChild<QObject*>(
        QStringLiteral("_rt_EdgeColumnGuard"), Qt::FindDirectChildrenOnly);
    return static_cast<EdgeColumnGuard*>(obj);
}

void EdgeColumnGuard::watchDock(QDockWidget* dock)
{
    if (!dock || m_watched.contains(dock)) return;
    m_watched.insert(dock);
    connect(dock, &QObject::destroyed, this, [this, dock] { m_watched.remove(dock); });
    connect(dock, &QDockWidget::topLevelChanged,
            this, [this, dockPtr = QPointer<QDockWidget>(dock)](bool floating) {
        if (!floating || !dockPtr || dockPtr->parentWidget() != m_edgeCol) return;
        onDockFloated(dockPtr);
    });
}

void EdgeColumnGuard::cancelPending()
{
    // A reset may reuse the same dock in another layout before the next poll.
    for (auto* timer : findChildren<QTimer*>(QString(), Qt::FindDirectChildrenOnly)) {
        timer->stop();
        timer->deleteLater();
    }
}

void EdgeColumnGuard::onDockFloated(QPointer<QDockWidget> dock)
{
    if (!dock) return;
    auto* timer = new QTimer(this);
    timer->setInterval(50);
    connect(timer, &QTimer::timeout, this,
            [this, dock, timer]() {
        if ((QApplication::mouseButtons() & Qt::LeftButton) ||
            (dock && dock->property("_rt_edgeDrop").toBool())) return;
        timer->stop();
        timer->deleteLater();
        if (!dock || !m_host || !m_edgeCol || !dock->isFloating() ||
            dock->parentWidget() != m_edgeCol) {
            checkEmpty();
            return;
        }
        m_host->addDockWidget(Qt::TopDockWidgetArea, dock);
        dock->setFloating(true);
        dock->show();
        dock->raise();
        checkEmpty();
    });
    timer->start();
}

void EdgeColumnGuard::checkEmpty()
{
    if (!m_edgeCol || !m_edgeCol->isVisible()) return;
    // A floating child may still be waiting for its own handoff to m_host.
    if (m_edgeCol->findChild<QDockWidget*>()) return;
    m_edgeCol->hide();
    m_edgeCol->deleteLater();
}

// ═════════════════════════════════════════════════════════════════════════════
