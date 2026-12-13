#pragma once
#include <QtWidgets>
namespace studio2 {
// Keep a usable strip of the title bar on one display. Respect valid
// negative coordinates and floating groups spanning two monitors.
inline QRect reachableFrame(QRect frame,const QList<QRect>& displays) {
    if(!frame.isValid() || displays.isEmpty()) return frame;
    QRect title(frame.x(),frame.y(),frame.width(),std::min(frame.height(),32));
    QRect best;
    qint64 distance=std::numeric_limits<qint64>::max();
    for(const auto &screen:displays) {
        if(!screen.isValid()) continue;
        auto hit=screen.intersected(title);
        if(hit.width()>=std::min(100,title.width()) &&
           hit.height()>=std::min(22,title.height())) return frame;
        const auto delta=title.center()-screen.center();
        auto d=qint64(delta.x())*delta.x()+qint64(delta.y())*delta.y();
        if(d<distance) { best=screen; distance=d; }
    }
    if(!best.isValid()) return frame;
    frame.setSize(frame.size().boundedTo(best.size()));
    frame.moveTo(std::clamp(frame.left(),best.left(),best.right()-frame.width()+1),
                 std::clamp(frame.top(),best.top(),best.bottom()-frame.height()+1));
    return frame;
}
inline int rescuePanels(QWidget *host) {
    if(!host) return 0;
    QList<QRect> displays;
    for(auto screen:QGuiApplication::screens()) displays<<screen->availableGeometry();
    int moved=0;
    QSet<QWidget*> seen;
    for(auto dock:host->findChildren<QDockWidget*>()) {
        auto window=dock->window();
        if(!window || window==host->window() || !window->isVisible() ||
           window->isMaximized() || window->isMinimized() || seen.contains(window)) continue;
        seen.insert(window);
        auto old=window->frameGeometry();
        auto safe=reachableFrame(old,displays);
        if(old==safe) continue;
        auto borders=old.size()-window->size();
        if(old.size()!=safe.size()) window->resize(safe.size()-borders);
        window->move(safe.topLeft());
        ++moved;
    }
    return moved;
}

// A screen change can happen while a native title drag is still active.
// Wait for the last move and mouse release, then use the *current* screen
// geometry. Only floating windows containing this workspace's docks move.
class PanelRecovery final : public QObject {
    QPointer<QWidget> workspace;
    QTimer settle;
    void watchScreen(QScreen *screen) {
        connect(screen,&QScreen::availableGeometryChanged,this,[this]{schedule();});
        connect(screen,&QScreen::geometryChanged,this,[this]{schedule();});
    }
public:
    explicit PanelRecovery(QWidget *host) : QObject(host),workspace(host) {
        settle.setSingleShot(true);
        connect(&settle,&QTimer::timeout,this,[this]{
            if(!workspace || !workspace->isVisible()) return;
            if(QApplication::mouseButtons()!=Qt::NoButton) {
                schedule();
                return;
            }
            rescuePanels(workspace);
        });
        for(auto screen:QGuiApplication::screens()) watchScreen(screen);
        connect(qApp,&QGuiApplication::screenAdded,this,[this](QScreen *screen){
            watchScreen(screen);
            schedule();
        });
        connect(qApp,&QGuiApplication::screenRemoved,this,[this]{schedule();});
        qApp->installEventFilter(this);
    }
    void schedule() { settle.start(170); }
    bool eventFilter(QObject *object,QEvent *event) override {
        switch(event->type()) {
        case QEvent::Show:
        case QEvent::Move:
        case QEvent::WindowStateChange:
            break;
        default:
            return false;
        }
        if(object==workspace && event->type()==QEvent::Show) schedule();
        else if(auto widget=qobject_cast<QWidget*>(object); widget && widget->isWindow()) {
            for(auto parent=widget->parentWidget();parent;parent=parent->parentWidget())
                if(parent==workspace) {schedule(); break;}
        }
        return false;
    }
};
}
