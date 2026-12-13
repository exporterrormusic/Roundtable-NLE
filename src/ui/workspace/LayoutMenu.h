#pragma once
#include "panels/timeline/Layouts.h"
#include "DockSafety.h"
#include "MainWindow.h"
#include "Settings.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "panels/monitors/ProgramMonitor.h"
#include <spdlog/spdlog.h>

namespace studio2::layouts {
inline Layout capture(rt::MainWindow &window) {
    QTemporaryDir tmp;
    if(!tmp.isValid()) return {};
    QSettings store(tmp.filePath("current.ini"),QSettings::IniFormat);
    store.beginGroup("view");
    window.timelineWorkspace()->saveDockLayout(store);
    store.endGroup();
    return read(store,"view");
}

inline bool apply(rt::MainWindow &window,const Layout &layout) {
    if(layout.isEmpty() || !isState(layout.value("dockState").toByteArray())) return false;
    auto settings=rt::appSettings();
    window.setCurrentPage(rt::Page::Timeline);
    auto *timeline=window.timelineWorkspace();
    if(!timeline || !timeline->isVisible()) return false;
    const auto current=capture(window);
    if(current.isEmpty()) return false;
    const QString id="Imported-"+QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto key="WorkspacePresets/"+id;
    const auto cleanup=qScopeGuard([&]{settings.remove(key);settings.sync();});
    if(!write(settings,key,layout)) return false;
    // The native preset loader also leaves Dual Monitors safely, clears any
    // maximized panel and cancels a drag before reparenting dock widgets.
    if(!window.restoreWorkspacePreset(id)) {
        if(write(settings,key,current)) window.restoreWorkspacePreset(id);
        return false;
    }
    studio2::rescuePanels(timeline);
    if(auto monitor=timeline->programMonitor()) monitor->resetViewState();
    return true;
}

inline bool install(rt::MainWindow &window) {
    auto layouts=std::make_shared<Library>(library(libraryPath()));
    QMenu *menu=nullptr;
    for(auto action:window.menuBar()->actions()) {
        if(action->menu() && action->text().remove('&')=="Window") menu=action->menu();
    }
    if(!menu) return false;
    if(auto timeline=window.timelineWorkspace()) new studio2::PanelRecovery(timeline);
    QObject::connect(menu,&QMenu::aboutToShow,&window,[&window,menu,layouts]{
        // The editor rebuilds this menu on every open.
        QMenu *work=nullptr;
        for(auto action:menu->actions())
            if(action->menu() && action->text()=="Workspaces") work=action->menu();
        if(!work) return;
        auto group=new QMenu("Original Roundtable",work);
        group->setObjectName("OriginalRoundtableLayouts");
        auto first=work->actions().value(0);
        work->insertMenu(first,group);
        auto use=new QAction("Use Current Layout at Startup",work);
        use->setEnabled(!window.dualMonitorWorkspaceActive());
        work->insertAction(first,use);
        auto rescue=new QAction("Bring Floating Panels On Screen",work);
        work->insertAction(first,rescue);
        QObject::connect(rescue,&QAction::triggered,&window,[&window] {
            window.setCurrentPage(rt::Page::Timeline);
            int n=studio2::rescuePanels(window.timelineWorkspace());
            window.statusBar()->showMessage(n ? QString("Recovered %1 floating panel window(s)").arg(n)
                                               : "Floating panel title bars are on screen",4000);
        });
        work->insertSeparator(first);
        QObject::connect(use,&QAction::triggered,&window,[&window] {
            window.setCurrentPage(rt::Page::Timeline);
            auto local=rt::appSettings();
            auto before=read(local,startup);
            auto now=capture(window);
            if(now.isEmpty() || (!before.isEmpty() && !write(local,"WorkspacePresets/Previous startup",before))
               || !write(local,startup,now)) {
                QMessageBox::warning(&window,"Timeline layout","Could not save this layout.");
                return;
            }
            window.statusBar()->showMessage("Current Timeline layout saved for startup",4000);
        });
        auto display=[&window](Layout layout,const QString &name) {
            if(!apply(window,layout)) {
                QMessageBox::warning(&window,"Timeline layout","Unable to load that Roundtable layout.");
                return;
            }
            window.statusBar()->showMessage(name+" loaded. Choose Use Current Layout at Startup to keep it.",6500);
        };
        auto add=[&](const QString &key,QString label) {
            if(!layouts->contains(key)) return;
            auto action=group->addAction(label.replace("&","&&"),&window,[=]{
                display(layouts->value(key),key.section('/',-1));
            });
            action->setObjectName("Layout/"+key);
        };
        add("Presets/USE_AS_DEFAULT","Original startup layout");
        add("Last session","Last session");
        add("Dual monitors","Dual Monitors workspace");
        group->addSeparator();
        for(auto it=layouts->cbegin();it!=layouts->cend();++it)
            if(it.key().startsWith("Presets/") && it.key()!="Presets/USE_AS_DEFAULT")
                add(it.key(),it.key().mid(8));
        group->addSeparator();
        group->addAction("Load Layout File…",&window,[&window,display] {
            auto path=QFileDialog::getOpenFileName(&window,"Load Timeline layout",{},"Roundtable workspace (*.bin)");
            if(!path.isEmpty()) display(fromFile(path),QFileInfo(path).fileName());
        });
        group->addAction("Refresh from Original Roundtable",&window,[&window,layouts]{
            auto updated=original();
            if(!snapshot(updated,libraryPath())) {
                QMessageBox::warning(&window,"Timeline layouts",
                    "Could not copy saved layouts from this PC. The existing layout library was kept.");
                return;
            }
            *layouts=updated;
            window.statusBar()->showMessage("Original layouts refreshed. Reopen Workspaces to choose one.",5000);
        });
    });
    return true;
}

inline bool verify(rt::MainWindow &window) {
    auto source=library(libraryPath());
    if(source.isEmpty()) return false;
    window.setAttribute(Qt::WA_DontShowOnScreen);
    window.resize(1600,900);
    window.show();
    window.setCurrentPage(rt::Page::Timeline);
    QApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
    auto matches=[&](const Layout &expected) {
        const auto actual=capture(window);
        if(actual.isEmpty()) return false;
        const auto saved=expected.value("edgeColumns").toStringList();
        const auto active=actual.value("edgeColumns").toStringList();
        if(saved.size()!=active.size()) return false;
        for(int i=0;i<saved.size();++i) {
            auto members=[](QString column){
                auto labels=column.section(':',1).split('|');
                labels.sort();
                return column.section(':',0,0)+":"+labels.join('|');
            };
            if(members(saved[i])!=members(active[i])) return false;
        }
        const auto closed=expected.value("closedDocks").toStringList();
        for(auto dock:window.timelineWorkspace()->findChildren<QDockWidget*>()) {
            if(window.dockForPanel(dock->objectName())!=dock) continue;
            if(dock->isHidden()!=closed.contains(dock->objectName())) return false;
        }
        return true;
    };
    if(!matches(source.value("Presets/USE_AS_DEFAULT"))) {
        spdlog::error("Original startup dock layout does not match");
        return false;
    }
    for(auto action:window.menuBar()->actions())
        if(action->menu() && action->text().remove('&')=="Window") action->menu()->aboutToShow();
    auto menu=window.findChild<QMenu*>("OriginalRoundtableLayouts");
    if(!menu) return false;
    for(auto it=source.cbegin();it!=source.cend();++it) {
        auto action=menu->findChild<QAction*>("Layout/"+it.key());
        if(!action) return false;
        action->trigger();
        QApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
        if(!matches(it.value())) {
            spdlog::error("Dock layout mismatch for {}",it.key().toStdString());
            return false;
        }
        spdlog::info("Verified imported layout {}",it.key().toStdString());
    }
    return true;
}
} // namespace studio2::layouts
