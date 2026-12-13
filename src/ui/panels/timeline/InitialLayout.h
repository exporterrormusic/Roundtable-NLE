#pragma once
#include "Layouts.h"
#include <functional>
#include <spdlog/spdlog.h>

namespace studio2::initial {
using Docks=QMap<QString,QDockWidget*>;
using Layout=layouts::Layout;
constexpr auto prepared="studioPreparedTimeline";

// Build the fallback with empty dock shells. The real project bin, inspectors
// and native monitors never have to occupy these temporary positions.
inline QByteArray fallback(const Docks &panels) {
    QMainWindow frame;
    frame.setDockNestingEnabled(true);
    frame.setCentralWidget(new QWidget);
    Docks docks;
    for(auto name:panels.keys()) {
        auto dock=new QDockWidget(name,&frame);
        dock->setObjectName(name);
        docks.insert(name,dock);
    }
    auto bin=docks.value("Project Bin");
    auto source=docks.value("Source Monitor");
    auto program=docks.value("Program Monitor");
    auto inspector=docks.value("Effect Controls");
    if(!bin || !source || !program || !inspector) return {};
    frame.addDockWidget(Qt::TopDockWidgetArea,bin);
    frame.splitDockWidget(bin,source,Qt::Horizontal);
    frame.splitDockWidget(source,program,Qt::Horizontal);
    frame.splitDockWidget(program,inspector,Qt::Horizontal);
    for(auto it=docks.cbegin();it!=docks.cend();++it) {
        auto dock=it.value();
        if(dock==bin || dock==source || dock==program || dock==inspector) continue;
        if(it.key()=="Tools") frame.addDockWidget(Qt::LeftDockWidgetArea,dock);
        else if(it.key()=="Audio Meters") frame.addDockWidget(Qt::RightDockWidgetArea,dock);
        else frame.tabifyDockWidget(it.key()=="Voice Generator"?bin:inspector,dock);
    }
    bin->raise();
    inspector->raise();
    return frame.saveState(4);
}

inline bool restore(QMainWindow *frame,const QByteArray &state) {
    if(state.size()<10) return false;
    const auto version=qFromBigEndian<quint32>(state.constData()+4);
    return version<=4 && frame->restoreState(state,int(version));
}

inline QMainWindow *newColumn(QSplitter *splitter) {
    auto host=new QMainWindow(splitter,Qt::Widget);
    host->setWindowFlags(Qt::Widget);
    host->setObjectName("EdgeColumn");
    host->setMinimumWidth(150);
    host->setDockOptions(QMainWindow::AllowNestedDocks|QMainWindow::AllowTabbedDocks|QMainWindow::GroupedDragging);
    host->setTabPosition(Qt::AllDockWidgetAreas,QTabWidget::North);
    for(auto corner:{Qt::TopLeftCorner,Qt::TopRightCorner}) host->setCorner(corner,Qt::TopDockWidgetArea);
    for(auto corner:{Qt::BottomLeftCorner,Qt::BottomRightCorner}) host->setCorner(corner,Qt::BottomDockWidgetArea);
    auto center=new QWidget(host);
    center->setMaximumSize(0,0);
    host->setCentralWidget(center);
    host->statusBar()->hide();
    return host;
}

// The first layout has no live window to take apart. Resolve every panel's
// owner before Qt measures anything. Floating layouts still need screen geometry.
inline bool prepare(QSplitter *splitter,QMainWindow *inner,const Docks &panels,
                    const Layout &layout,const std::function<void(QMainWindow*)> &watch) {
    spdlog::info("Initial layout input: {} keys, {} hosts, visible={}",layout.size(),splitter->count(),splitter->isVisible());
    if(layout.isEmpty() || splitter->isVisible() || splitter->count()!=1 || splitter->widget(0)!=inner)
        return false;
    for(auto it=layout.cbegin();it!=layout.cend();++it)
        if(it.key().startsWith("floatingDocks/")) return false;
    const auto meta=layout.value("edgeColumns").toStringList();
    const auto closed=layout.value("closedDocks").toStringList();
    if(closed.size()>=panels.size() || layout.value("edgeSplitterSizes").toList().size()!=meta.size()+1) return false;
    QList<QStringList> groups;
    QSet<QString> assigned;
    bool right=false;
    for(int i=0;i<meta.size();++i) {
        auto field=meta.at(i);
        if(field.startsWith("right:")) right=true;
        else if(!field.startsWith("left:") || right) return false;
        auto names=field.section(':',1).split('|',Qt::SkipEmptyParts);
        if(names.isEmpty() || layout.value("edgeColumnStates/"+QString::number(i)).toByteArray().isEmpty()) return false;
        for(auto name:names) {
            if(!panels.value(name) || assigned.contains(name)) return false;
            assigned.insert(name);
        }
        groups.push_back(names);
    }
    QList<QMainWindow*> hosts;
    bool ok=true;
    for(int i=0;i<groups.size();++i) {
        auto host=newColumn(splitter);
        hosts.push_back(host);
        if(meta.at(i).startsWith("left:")) splitter->insertWidget(splitter->indexOf(inner),host);
        else splitter->addWidget(host);
        for(auto name:groups.at(i)) host->addDockWidget(Qt::TopDockWidgetArea,panels.value(name));
        if(!restore(host,layout.value("edgeColumnStates/"+QString::number(i)).toByteArray())) ok=false;
    }
    for(auto it=panels.cbegin();it!=panels.cend();++it)
        if(!assigned.contains(it.key())) inner->addDockWidget(Qt::TopDockWidgetArea,it.value());
    if(!restore(inner,layout.value("dockState").toByteArray())) ok=false;
    for(auto dock:panels) {
        auto parent=qobject_cast<QMainWindow*>(dock->parentWidget());
        // The imported layout can remember a detached position for a closed
        // panel (History and Scopes). Keep it hidden until explicitly opened.
        if(parent && dock->isFloating() && closed.contains(dock->objectName())) {
            dock->hide();
            continue;
        }
        if(!parent || dock->isFloating() || parent->dockWidgetArea(dock)==Qt::NoDockWidgetArea) {
            spdlog::warn("Cannot prepare dock {}: host={} floating={}",dock->objectName().toStdString(),parent!=nullptr,dock->isFloating());
            ok=false;
        }
    }
    if(!ok) {
        for(auto dock:panels) {
            if(dock->isFloating()) dock->setFloating(false);
            if(dock->parentWidget()!=inner) dock->setParent(inner);
        }
        qDeleteAll(hosts);
        return false;
    }
    for(auto dock:panels) dock->setVisible(!closed.contains(dock->objectName()));
    for(auto host:hosts) {
        if(watch) watch(host);
        host->show();
    }
    splitter->setProperty(prepared,layout);
    return true;
}

// Match exactly once. Another preset, a changed default, or a moved panel
// before first use must take the normal live-layout path.
inline bool finish(QSplitter *splitter,QMainWindow *inner,const Docks &panels,
                   const QByteArray &state,const QStringList &meta,const QList<QByteArray> &edges,
                   const QList<int> &sizes,const QStringList &closed) {
    if(!splitter) return false;
    const auto layout=splitter->property(prepared).toMap();
    splitter->setProperty(prepared,{});
    if(layout.isEmpty() || layout.value("dockState").toByteArray()!=state ||
       layout.value("edgeColumns").toStringList()!=meta || edges.size()!=meta.size() ||
       layout.value("closedDocks").toStringList()!=closed ||
       sizes.size()!=splitter->count() || sizes.size()!=meta.size()+1) return false;
    QSet<QString> side;
    int index=0;
    for(int i=0;i<meta.size();++i) {
        if(layout.value("edgeColumnStates/"+QString::number(i)).toByteArray()!=edges.at(i)) return false;
        if(splitter->widget(index)==inner) ++index;
        auto host=splitter->widget(index++);
        for(auto name:meta.at(i).section(':',1).split('|',Qt::SkipEmptyParts)) {
            if(!panels.value(name) || panels.value(name)->parentWidget()!=host) return false;
            side.insert(name);
        }
    }
    for(auto dock:panels) {
        if((dock->isFloating() && !dock->isHidden()) || dock->isHidden()!=closed.contains(dock->objectName())) return false;
        if(!side.contains(dock->objectName()) && dock->parentWidget()!=inner) return false;
    }
    splitter->refresh();
    splitter->setSizes(sizes);
    spdlog::info("TimelineWorkspace dock layout restored directly ({} panels, {} edge columns)",panels.size(),meta.size());
    return true;
}
} // namespace studio2::initial
