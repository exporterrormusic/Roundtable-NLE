#pragma once
#include "panels/export/ExportPanel.h"
#include "MainWindow.h"
#include "timeline/Timeline.h"
#include <QtWidgets>
#include <spdlog/spdlog.h>

namespace studio2 {
// Exercise the same panel, snapshot, preflight, compositor, encoder and
// muxer as pressing Start Export. Only used with a private working copy.
inline bool checkDelivery(rt::MainWindow &mw) {
    const auto args=QCoreApplication::arguments();
    const int arg=args.indexOf("--check-delivery");
    if(arg<0) return true;
    if(!args.contains("--check-gpu") || !args.contains("--capture-workspace")) return false;
    auto dest=QFileInfo(args.value(arg+1));
    if(!dest.isAbsolute() || dest.exists() || !dest.dir().exists() ||
       dest.suffix().toLower()!="mp4") return false;
    auto timeline=mw.timeline();
    bool ok=false;
    int seconds=3;
    const auto durationArg=args.indexOf("--check-seconds");
    if(durationArg>=0) {
        seconds=args.value(durationArg+1).toInt(&ok);
        if(!ok || seconds<1 || seconds>86400) return false;
    }
    auto start=args.value(arg+2).toInt(&ok);
    const bool whole=args.contains("--check-whole");
    if(!ok || start<0 || start>86400 || !timeline) return false;
    if(whole) {
        if(start || durationArg>=0 || timeline->duration()<=0 || timeline->duration()>86400LL*48000) return false;
        seconds=int((timeline->duration()+47999)/48000);
        spdlog::info("Whole delivery expected ticks {}",timeline->duration());
    } else if(timeline->duration()<(start+seconds)*48000LL) return false;
    auto in=timeline->inPoint(),out=timeline->outPoint();
    auto reset=qScopeGuard([=] { timeline->setInPoint(in); timeline->setOutPoint(out); });
    if(!whole) {
        timeline->setInPoint(start*48000LL);
        timeline->setOutPoint((start+seconds)*48000LL);
    }
    mw.setCurrentPage(rt::Page::Export);
    auto panel=mw.exportPanel();
    if(!panel || !panel->jobList() || panel->jobList()->count()!=0) return false;
    auto preset=panel->presetCombo()->findText("YouTube 1080p 30fps");
    if(preset<0) return false;
    panel->presetCombo()->setCurrentIndex(preset);
    bool found=false;
    for(auto box:panel->findChildren<QComboBox*>()) {
        if(box->itemText(0)=="Entire Sequence") {
            box->setCurrentIndex(whole?0:1);
            found=true;
        }
    }
    panel->outputPath()->setText(dest.absoluteFilePath());
    auto cfg=panel->buildJobConfig();
    spdlog::info("Delivery check requested frames [{}..{})",cfg.startFrame,cfg.endFrame);
    if(!found || cfg.audioOnly || cfg.startFrame!=30*start || cfg.endFrame!=(whole?0:30*(start+seconds)) ||
       cfg.outputPath!=std::filesystem::path(dest.absoluteFilePath().toStdWString())) return false;
    bool success=false,done=false;
    QEventLoop wait;
    QTimer timeout,dialogs;
    timeout.setSingleShot(true);
    QObject::connect(panel,&rt::ExportPanel::exportFinished,&wait,[&](uint32_t,bool result,QString msg){
        spdlog::info("Delivery result {} {}",result,msg.toStdString());
        success=result;
        done=true;
        wait.quit();
    });
    QObject::connect(&dialogs,&QTimer::timeout,&wait,[&] {
        if(auto box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            spdlog::warn("Delivery notice {}",box->windowTitle().toStdString());
            if(box->windowTitle()=="Hardware encoder unavailable") box->accept();
            else box->reject();
        }
    });
    QObject::connect(&timeout,&QTimer::timeout,&wait,&QEventLoop::quit);
    dialogs.start(200);
    timeout.start(180000+seconds*4000);
    if(args.contains("--check-queue")) {
        if(!QMetaObject::invokeMethod(panel,"onAddToQueue",Qt::DirectConnection) ||
           panel->jobList()->count()!=1) return false;
        if(!QMetaObject::invokeMethod(panel,"onStartQueue",Qt::DirectConnection)) return false;
    } else panel->startButton()->click();
    if(!done && (panel->jobList()->count() || panel->isExporting())) wait.exec();
    if(!done && panel->isExporting()) panel->cancelButton()->click();
    if(!success) spdlog::error("Delivery check stopped: {}",panel->statusLabel()->text().toStdString());
    return done && success && QFileInfo(dest.absoluteFilePath()).size()>1024;
}
}
