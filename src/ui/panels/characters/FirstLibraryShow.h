#pragma once
#include <QEvent>
#include <QListWidget>
#include <functional>

namespace studio2 {
// These lists only display thumbnails. Model, alias and preset lookups stay
// synchronous so the first Sync to Timeline can use them without visiting Compose.
class FirstLibraryShow final : public QObject {
    std::function<void()> populate;
public:
    static bool defer(QListWidget *list,std::function<void()> load) {
        if (!list || list->isVisible()) return false;
        auto pending=list->property("studioPendingLibrary");
        if (pending.isValid()) return pending.toBool();
        new FirstLibraryShow(list,std::move(load));
        return true;
    }
    FirstLibraryShow(QListWidget *list,std::function<void()> load)
        : QObject(list),populate(std::move(load)) {
        list->setProperty("studioPendingLibrary",true);
        list->installEventFilter(this);
    }
    bool eventFilter(QObject *list,QEvent *event) override {
        if(event->type()==QEvent::Show) {
            list->removeEventFilter(this);
            list->setProperty("studioPendingLibrary",false);
            auto load=std::move(populate);
            deleteLater();
            load();
        }
        return false;
    }
};
}
