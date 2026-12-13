#pragma once
#include "../editor/InitialLayout.h"
#include <iostream>

namespace studio2::initial {
inline bool testInitialLayout() {
    const auto require=[](bool pass,const char *message) {
        if(!pass) std::cerr<<"Initial layout failed: "<<message<<std::endl;
        return pass;
    };
    const QStringList left{"Project Bin","Effects"},right{"Properties","History"};
    const QStringList middle{"Source Monitor","Program Monitor","Effect Controls"};
    const auto make=[](QMainWindow *host,const QString &name) {
        auto dock=new QDockWidget(name,host);
        dock->setObjectName(name);
        dock->setWidget(new QLabel(name));
        return dock;
    };
    auto state=[&](const QStringList &names,bool tabs) {
        QMainWindow window;
        window.setDockNestingEnabled(true);
        window.setAnimated(false);
        window.resize(1000,700);
        auto first=make(&window,names.first());
        window.addDockWidget(Qt::TopDockWidgetArea,first);
        for(int i=1;i<names.size();++i) {
            auto dock=make(&window,names[i]);
            if(tabs) window.tabifyDockWidget(first,dock);
            else window.splitDockWidget(first,dock,Qt::Horizontal);
            if(names[i]=="History") dock->hide();
        }
        first->raise();
        return window.saveState(4);
    };
    const QStringList meta{"left:"+left.join('|'),"right:"+right.join('|')};
    const QList<QByteArray> edgeStates{state(left,true),state(right,true)};
    const auto body=state(middle,false);
    const QStringList closed{"History"};
    Layout input{{"edgeColumns",meta},{"dockState",body},{"closedDocks",closed},
                 {"edgeSplitterSizes",QVariantList{320,880,400}},
                 {"edgeColumnStates/0",edgeStates.first()},{"edgeColumnStates/1",edgeStates.last()}};
    QSplitter splitter;
    splitter.setAttribute(Qt::WA_DontShowOnScreen);
    splitter.setChildrenCollapsible(false);
    splitter.setHandleWidth(2);
    splitter.resize(1604,820);
    auto inner=new QMainWindow;
    inner->setWindowFlags(Qt::Widget);
    inner->setDockNestingEnabled(true);
    splitter.addWidget(inner);
    Docks docks;
    for(auto name:left+middle+right) docks.insert(name,make(inner,name));
    int guarded=0;
    auto perform=[&](const Layout &layout) {
        return prepare(&splitter,inner,docks,layout,[&](auto*){++guarded;});
    };
    auto floating=input;
    floating["floatingDocks/Properties/geometry"]=QByteArray("unavailable");
    auto duplicate=input;
    duplicate["edgeColumns"]=QStringList{meta.first(),"right:Project Bin"};
    if(!require(!perform(floating) && !perform(duplicate) && splitter.count()==1 && !guarded,
                "unsafe layout changed live ownership")) return false;
    auto incomplete=input;
    incomplete["edgeColumnStates/1"]=QByteArray("invalid");
    if(!require(!perform(incomplete) && splitter.count()==1 && !guarded,"failed startup rollback")) return false;
    for(auto dock:docks)
        if(!require(dock->parentWidget()==inner,"rollback orphaned a panel")) return false;
    if(!require(perform(input) && guarded==2,"valid first layout")) return false;
    splitter.show();
    auto apply=[&]{return finish(&splitter,inner,docks,body,meta,edgeStates,{320,880,400},closed);};
    if(!require(apply() && !apply(),"consume exactly once")) return false;
    QApplication::processEvents();
    auto sizes=splitter.sizes();
    if(!require(sizes.size()==3 && qAbs(sizes.first()-320)<=4 && qAbs(sizes.last()-400)<=4,
                "side column widths")) return false;
    for(auto name:middle+QStringList{"Properties"}) {
        auto dock=docks.value(name);
        if(!require(dock->isVisible() && dock->geometry().intersected(dock->parentWidget()->rect()).width()>40,
                    "visible panel outside its host")) return false;
    }
    auto bin=docks.value("Project Bin"),effects=docks.value("Effects");
    auto column=qobject_cast<QMainWindow*>(splitter.widget(0));
    if(!require(column && bin->parentWidget()==column && column->tabifiedDockWidgets(bin).contains(effects)
                && docks.value("History")->isHidden(),"tab membership or closed panel")) return false;
    for(auto chosen:{effects,bin}) {
        chosen->raise();
        QApplication::processEvents();
        auto visible=chosen->geometry().intersected(column->rect());
        if(!require(visible.width()>sizes.first()*0.8 && visible.height()>splitter.height()*0.7,
                    "raised tab usable area")) return false;
    }
    return true;
}
}
