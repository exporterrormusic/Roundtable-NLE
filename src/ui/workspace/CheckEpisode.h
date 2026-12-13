#pragma once
#include "WorkingCopy.h"
#include "CheckDelivery.h"
#include "MainWindow.h"
#include "panels/project/ProjectPanel.h"
#include "panels/audio/AudioSync.h"
#include "project/Project.h"
#include "timeline/Timeline.h"
#include <QtWidgets>
#include <spdlog/spdlog.h>

namespace studio2 {
// Only called in capture mode with a temporary INI store and projects folder.
// Run the normal panel -> controller -> async load path on a verified copy.
inline bool checkEpisode(rt::MainWindow &mw,const QString &directory) {
    auto args=QCoreApplication::arguments();
    int i=args.indexOf("--check-episode");
    if (i<0) return true;
    if (i+1>=args.size()) return false;
    auto source=args.at(i+1);
    QString error;
    const auto before=hashFile(source);
    auto copy=makeWorkingCopy(source,QDir(directory+"/projects"),error);
    if(copy.isEmpty()) return false;
    mw.setAttribute(Qt::WA_DontShowOnScreen);
    mw.resize(1600,900);
    mw.show();
    const auto info=QFileInfo(copy);
    QElapsedTimer timer;
    timer.start();
    mw.projectPanel()->openProject(info.completeBaseName(),copy);
    auto loaded=[&]{
        return mw.currentProject() && mw.currentProject()->filePath()==std::filesystem::path(copy.toStdWString())
            && mw.currentProject()->sequenceCount()>0 && mw.timeline()==mw.currentProject()->timeline();
    };
    while (!loaded() && timer.elapsed()<60000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents,30);
        QThread::msleep(8);
    }
    if(!loaded()) return false;
    const auto opened=timer.elapsed();
    const auto tracks=mw.timeline()->trackCount();
    const auto duration=mw.timeline()->duration();
    const auto sequences=mw.currentProject()->sequenceCount();
    spdlog::info("Working copy open: {} ms, {} sequences, {} tracks",opened,sequences,tracks);
    for(auto page:{rt::Page::Timeline,rt::Page::Audio,rt::Page::Timeline,rt::Page::Projects}) {
        timer.restart();
        mw.setCurrentPage(page);
        spdlog::info("Workspace {} dispatch only: {} ms",int(page),timer.elapsed());
        QCoreApplication::processEvents(QEventLoop::AllEvents,60);
        spdlog::info("Workspace {} dispatch and first event pass: {} ms",int(page),timer.elapsed());
        if (!loaded() || page!=mw.currentPage() || tracks!=mw.timeline()->trackCount() ||
            duration!=mw.timeline()->duration() || sequences!=mw.currentProject()->sequenceCount()) return false;
        if(page==rt::Page::Audio && !mw.audioSync()->findChild<QWidget*>("SourceSidebar")->isVisible()) return false;
    }
    if(!checkDelivery(mw)) return false;
    if(mw.currentPage()!=rt::Page::Projects) mw.setCurrentPage(rt::Page::Projects);
    return tracks>0 && duration>0 && before==hashFile(source);
}
}
