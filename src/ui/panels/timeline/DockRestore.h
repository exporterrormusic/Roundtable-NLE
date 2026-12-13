#pragma once
#include <QPointer>
#include <QTimer>
#include <functional>
#include <vector>

namespace studio2 {
// A layout restore can synchronously resize and move each native display
// several times. Paint the final geometry once. Live mouse drags still use
// the immediate resize path. Never process the event queue mid-restore.
class DockRestore final {
    struct Redraw {
        QPointer<QObject> owner;
        std::function<void()> paint;
    };
    static inline thread_local DockRestore *active=nullptr;
    std::vector<Redraw> pending;
    DockRestore *previous=active;
public:
    DockRestore(){active=this;}
    DockRestore(const DockRestore&)=delete;
    ~DockRestore() {
        active=previous;
        for(auto &job:pending) {
            if(!job.owner) continue;
            if(previous) defer(job.owner,std::move(job.paint));
            else QTimer::singleShot(0,job.owner.data(),std::move(job.paint));
        }
    }
    static bool busy() {return active!=nullptr;}
    static void defer(QObject *owner,std::function<void()> redraw) {
        for(auto &job:active->pending)
            if(job.owner==owner) return;
        active->pending.push_back({owner,std::move(redraw)});
    }
};
}
