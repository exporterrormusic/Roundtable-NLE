/*
 * DockTabDragFilter.cpp — extracted from DockBehavior.cpp.
 *
 * Enables dragging tabs out of tab groups to create floating docks,
 * and provides wide resize borders on floating dock windows (Windows).
 */

#include "panels/timeline/DockBehavior.h"

#include <QDockWidget>
#include <QMainWindow>
#include <QTabBar>
#include <QTimer>
#include <QApplication>
#include <QCursor>
#include <QMouseEvent>
#include <QPoint>
#include <QSize>
#include <QWidget>

#ifdef _WIN32
#include <windows.h>
#include <windowsx.h>   // GET_X_LPARAM, GET_Y_LPARAM
#include <commctrl.h>
#pragma comment(lib, "Comctl32.lib")
#endif

#include <spdlog/spdlog.h>

// ═════════════════════════════════════════════════════════════════════════════
//  DockTabDragFilter
// ═════════════════════════════════════════════════════════════════════════════

DockTabDragFilter::DockTabDragFilter(QMainWindow* dockHost, QObject* parent)
    : QObject(parent), m_dockHost(dockHost) {}

void DockTabDragFilter::setEdgeDragWatcher(DockEdgeDragWatcher* watcher)
{
    if (m_edgeWatcher)
        disconnect(m_edgeWatcher.data(), nullptr, this, nullptr);
    m_edgeWatcher = watcher;
    if (watcher)
        connect(watcher, &DockEdgeDragWatcher::trackingCancelled, this, &DockTabDragFilter::clearPress);
}

void DockTabDragFilter::clearPress()
{
    m_pressedDock.clear();
    m_pressedBar.clear();
    m_dragging = false;
}

bool DockTabDragFilter::eventFilter(QObject* watched, QEvent* event)
{
    auto* tabBar = qobject_cast<QTabBar*>(watched);
    if (!tabBar) return false;

    switch (event->type()) {
    case QEvent::MouseButtonPress: {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() != Qt::LeftButton) break;
        clearPress();
        // A movable QTabBar can reorder tabs before the pointer leaves it.
        // Keep the actual dock selected at press, not its former index.
        m_pressedDock = dockForTabIndex(tabBar, tabBar->tabAt(me->position().toPoint()));
        if (m_pressedDock) {
            m_pressedBar = tabBar;
            m_pressPos = me->globalPosition().toPoint();
        }
        break;
    }
    case QEvent::MouseMove: {
        if (m_pressedBar != tabBar || !m_pressedDock) break;
        auto* me = static_cast<QMouseEvent*>(event);
        if (!(me->buttons() & Qt::LeftButton)) {
            clearPress();
            break;
        }
        const QPoint cursorPos = me->globalPosition().toPoint();
        if (!m_dragging && (cursorPos - m_pressPos).manhattanLength() < 30) break;
        m_dragging = true;
        if (tabBar->rect().adjusted(0, -10, 0, 10).contains(tabBar->mapFromGlobal(cursorPos)))
            break;

        const auto dock = m_pressedDock;
        clearPress();
        if (dock->isFloating() || !dock->features().testFlag(QDockWidget::DockWidgetFloatable))
            break;
        bool stillMember = false;
        for (int i = 0; i < tabBar->count(); ++i) {
            if (tabBar->tabText(i) == dock->windowTitle()) {
                stillMember = true;
                break;
            }
        }
        if (!stillMember) break;

        dock->setFloating(true);
        if (!dock || !dock->isFloating()) return true;
        QSize dockSize = dock->size();
        if (dockSize.width() < 200)  dockSize.setWidth(400);
        if (dockSize.height() < 150) dockSize.setHeight(300);
        dock->resize(dockSize);
        dock->move(cursorPos.x() - dockSize.width() / 2, cursorPos.y() - 15);
        dock->show();
        dock->raise();
        if (m_edgeWatcher)
            m_edgeWatcher->beginExternalDrag(dock);
        return true;
    }
    case QEvent::MouseButtonRelease:
    case QEvent::Hide:
    case QEvent::UngrabMouse:
        if (m_pressedBar == tabBar) clearPress();
        break;
    default:
        break;
    }
    return false;
}

QDockWidget* DockTabDragFilter::dockForTabIndex(QTabBar* tabBar, int index) const
{
    if (index < 0 || index >= tabBar->count()) return nullptr;
    const QString tabText = tabBar->tabText(index);
    auto* group = qobject_cast<QMainWindow*>(tabBar->parentWidget());
    if (!group) group = m_dockHost;
    for (auto* dock : group->findChildren<QDockWidget*>()) {
        if (dock->windowTitle() == tabText)
            return dock;
    }
    return nullptr;
}

// ═════════════════════════════════════════════════════════════════════════════
//  FloatingResizeFallbackFilter (Windows) & installDockResizeSubclass
// ═════════════════════════════════════════════════════════════════════════════

#ifdef _WIN32
static constexpr int kResizeBorderLogical = 12;

static LRESULT CALLBACK DockResizeSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR /*subclassId*/, DWORD_PTR /*refData*/)
{
    if (msg == WM_NCHITTEST) {
        LRESULT defResult = DefSubclassProc(hwnd, msg, wParam, lParam);
        switch (defResult) {
        case HTLEFT: case HTRIGHT: case HTTOP: case HTBOTTOM:
        case HTTOPLEFT: case HTTOPRIGHT: case HTBOTTOMLEFT: case HTBOTTOMRIGHT:
            return defResult;
        default: break;
        }
        RECT rc;
        GetWindowRect(hwnd, &rc);
        int x = GET_X_LPARAM(lParam) - rc.left;
        int y = GET_Y_LPARAM(lParam) - rc.top;
        int w = rc.right  - rc.left;
        int h = rc.bottom - rc.top;
        UINT dpi = GetDpiForWindow(hwnd);
        int border = MulDiv(kResizeBorderLogical, dpi, 96);
        bool atLeft   = x < border;
        bool atRight  = x >= w - border;
        bool atTop    = y < border;
        bool atBottom = y >= h - border;
        if (atTop    && atLeft)  return HTTOPLEFT;
        if (atTop    && atRight) return HTTOPRIGHT;
        if (atBottom && atLeft)  return HTBOTTOMLEFT;
        if (atBottom && atRight) return HTBOTTOMRIGHT;
        if (atLeft)              return HTLEFT;
        if (atRight)             return HTRIGHT;
        if (atTop)               return HTTOP;
        if (atBottom)            return HTBOTTOM;
        return defResult;
    }
    if (msg == WM_NCDESTROY)
        RemoveWindowSubclass(hwnd, DockResizeSubclassProc, 1);
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void installDockResizeSubclass(QDockWidget* dock)
{
    // A delayed retry must never subclass the containing workspace after
    // the floating dock has already been dropped back into a group.
    if (!dock || !dock->isFloating() || dock->window() != dock) return;
    const WId wid = dock->effectiveWinId();
    if (!wid) {
        QTimer::singleShot(150, dock, [dock]() {
            installDockResizeSubclass(dock);
        });
        return;
    }
    const HWND hwnd = reinterpret_cast<HWND>(wid);
    if (GetAncestor(hwnd, GA_ROOT) != hwnd || QWidget::find(wid) != dock) return;
    SetWindowSubclass(hwnd, DockResizeSubclassProc, 1, 0);
}

bool FloatingResizeFallbackFilter::nativeEventFilter(
    const QByteArray& eventType, void* message, qintptr* result)
{
    if (eventType != "windows_generic_MSG") return false;
    auto* msg = static_cast<MSG*>(message);
    if (msg->message != WM_NCHITTEST) return false;
    HWND hwnd = msg->hwnd;
    if (hwnd != GetAncestor(hwnd, GA_ROOT)) return false;
    LONG style = GetWindowLong(hwnd, GWL_STYLE);
    if (!(style & WS_THICKFRAME)) return false;
    if (!QWidget::find(reinterpret_cast<WId>(hwnd))) return false;
    RECT rc;
    GetWindowRect(hwnd, &rc);
    int x = GET_X_LPARAM(msg->lParam) - rc.left;
    int y = GET_Y_LPARAM(msg->lParam) - rc.top;
    int w = rc.right  - rc.left;
    int h = rc.bottom - rc.top;
    UINT dpi = GetDpiForWindow(hwnd);
    int border = MulDiv(kResizeBorderLogical, dpi, 96);
    bool atLeft   = x < border;
    bool atRight  = x >= w - border;
    bool atTop    = y < border;
    bool atBottom = y >= h - border;
    if (atTop    && atLeft)  { *result = HTTOPLEFT;     return true; }
    if (atTop    && atRight) { *result = HTTOPRIGHT;    return true; }
    if (atBottom && atLeft)  { *result = HTBOTTOMLEFT;  return true; }
    if (atBottom && atRight) { *result = HTBOTTOMRIGHT; return true; }
    if (atLeft)              { *result = HTLEFT;        return true; }
    if (atRight)             { *result = HTRIGHT;       return true; }
    if (atTop)               { *result = HTTOP;         return true; }
    if (atBottom)            { *result = HTBOTTOM;      return true; }
    return false;
}
#endif

// ═════════════════════════════════════════════════════════════════════════════
