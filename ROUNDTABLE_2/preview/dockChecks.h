#pragma once
#include "panels/timeline/DockBehavior.h"
#include <QTest>
#include <QtWidgets>
// Exercise the actual drag watcher with deterministic release coordinates. No OS cursor manipulation.
struct DockDragTestAccess
{
    using Mode = DockEdgeDragWatcher::DropMode;
    static bool exercise(Mode mode, bool group, bool fast = false, Qt::DockWidgetArea area = Qt::LeftDockWidgetArea)
    {
        QSplitter splitter;
        splitter.setAttribute(Qt::WA_DontShowOnScreen);
        auto host = new QMainWindow;
        host->setDockNestingEnabled(true);
        host->setAnimated(false);
        host->setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::North);
        splitter.addWidget(host);
        auto make = [&](QString name) {
            auto d = new QDockWidget(name, host);
            d->setObjectName(name);
            d->setWidget(new QLabel(name));
            d->setAttribute(Qt::WA_DontShowOnScreen);
            host->addDockWidget(area, d);
            return d;
        };
        auto target = make("Target");
        auto peer = group ? make("Peer") : nullptr;
        if (peer)
            host->tabifyDockWidget(target, peer);
        auto panel = make("Panel");
        DockEdgeDragWatcher w(host, &splitter, nullptr);
        w.m_overlay->setAttribute(Qt::WA_DontShowOnScreen);
        splitter.resize(1024, 680);
        splitter.show();
        panel->setFloating(true);
        panel->show();
        target->raise();
        QTest::qWait(30);
        auto pt = target->rect().center();
        if (mode == Mode::SplitLeft)
            pt.setX(target->width() / 8);
        if (mode == Mode::SplitRight)
            pt.setX(7 * target->width() / 8);
        if (mode == Mode::SplitAbove)
            pt.setY(target->height() / 8);
        if (mode == Mode::SplitBelow)
            pt.setY(7 * target->height() / 8);
        pt = target->mapToGlobal(pt);
        if (fast)
        {
            // Native title release before the watcher's first 30 ms poll.
            w.m_draggedDock = panel;
            w.m_initialCursorPos = pt - QPoint(95, 0);
            w.m_allowedAreas = panel->allowedAreas();
        }
        else
            w.beginExternalDrag(panel);
        w.finishDrag(pt);
        QTest::qWait(65);
        auto a = panel->geometry(), b = target->geometry();
        bool joined = host->tabifiedDockWidgets(target).contains(panel);
        bool ok = panel->isVisible() && !panel->isFloating() && host->rect().intersects(a) &&
                  joined == (mode == Mode::TabWith) && (!peer || host->tabifiedDockWidgets(target).contains(peer));
        if (mode == Mode::SplitLeft)
            ok &= a.right() < b.left();
        if (mode == Mode::SplitRight)
            ok &= b.right() < a.left();
        if (mode == Mode::SplitAbove)
            ok &= a.bottom() < b.top();
        if (mode == Mode::SplitBelow)
            ok &= b.bottom() < a.top();
        QFile f(QCoreApplication::applicationDirPath() + "/dock.log");
        f.open(QIODevice::Append);
        QDebug(&f) << "Dock case" << int(mode) << "tab group" << group << "area" << area << "quick" << fast << "panel"
                   << a << "target" << b << "floating" << panel->isFloating() << "tabified" << joined << "ok" << ok
                   << "\n";
        f.write("\n");
        return ok;
    }
    static bool edgeDrop(bool left, Mode mode, bool cancel=false)
    {
        QSplitter splitter;
        splitter.setAttribute(Qt::WA_DontShowOnScreen);
        auto host=new QMainWindow;
        auto edge=new QMainWindow;
        edge->setDockNestingEnabled(true);
        edge->setAnimated(false);
        edge->setTabPosition(Qt::AllDockWidgetAreas,QTabWidget::North);
        splitter.addWidget(left?edge:host);
        splitter.addWidget(left?host:edge);
        auto make=[](QMainWindow* parent,const QString &name) {
            auto dock=new QDockWidget(name,parent);
            dock->setObjectName(name);
            dock->setWidget(new QLabel(name));
            dock->setAttribute(Qt::WA_DontShowOnScreen);
            parent->addDockWidget(Qt::TopDockWidgetArea,dock);
            return dock;
        };
        auto target=make(edge,"Project Bin");
        auto peer=make(edge,"Effects");
        edge->tabifyDockWidget(target,peer);
        auto panel=make(host,"Scopes");
        auto anchor=make(host,"Timeline");
        DockEdgeDragWatcher w(host,&splitter,nullptr);
        w.m_overlay->setAttribute(Qt::WA_DontShowOnScreen);
        splitter.resize(1200,700);
        splitter.show();
        splitter.setSizes(left?QList<int>{330,870}:QList<int>{870,330});
        panel->setFloating(true);
        panel->show();
        target->raise();
        QTest::qWait(40);
        auto pt=target->rect().center();
        if(mode==Mode::SplitAbove) pt.setY(target->height()/8);
        if(mode==Mode::SplitBelow) pt.setY(7*target->height()/8);
        w.beginExternalDrag(panel);
        w.finishDrag(target->mapToGlobal(pt));
        if(cancel) w.cancelTracking();
        QTest::qWait(85);
        bool ok=target->isVisible() && peer->isVisible() && panel->isVisible() &&
            anchor->isVisible() && edge->tabifiedDockWidgets(target).contains(peer);
        if(cancel) ok &= panel->isFloating() && panel->parentWidget()==host;
        else {
            ok &= panel->parentWidget()==edge && !panel->isFloating() && edge->rect().intersects(panel->geometry());
            if(mode==Mode::TabWith) ok &= edge->tabifiedDockWidgets(target).contains(panel);
            if(mode==Mode::SplitAbove) ok &= panel->geometry().bottom()<target->geometry().top();
            if(mode==Mode::SplitBelow) ok &= panel->geometry().top()>target->geometry().bottom();
        }
        QFile f(QCoreApplication::applicationDirPath() + "/dock.log");
        f.open(QIODevice::Append);
        QDebug(&f)<<"Edge drop"<<ok<<left<<int(mode)<<"cancel"<<cancel
            <<panel->geometry()<<target->geometry()<<"peer tabs"<<edge->tabifiedDockWidgets(target).size();
        f.write("\n");
        return ok;
    }

    static int run()
    {
        bool ok = true;
        for (auto area : {Qt::LeftDockWidgetArea, Qt::TopDockWidgetArea})
            for (bool group : {false, true})
                for (auto mode : {Mode::TabWith, Mode::SplitLeft, Mode::SplitRight, Mode::SplitAbove, Mode::SplitBelow})
                    ok &= exercise(mode, group, false, area);
        ok &= exercise(Mode::TabWith, false, true);
        for(bool left:{false,true}) {
            for(auto mode:{Mode::TabWith,Mode::SplitAbove,Mode::SplitBelow})
                ok &= edgeDrop(left,mode);
            ok &= edgeDrop(left,Mode::SplitAbove,true);
        }
        return ok ? 0 : 1;
    }
};
