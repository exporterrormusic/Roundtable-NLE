#pragma once
#include "panels/comfy/ComfyPanel.h"
#include "panels/audio/ShowSession.h"

namespace motiontest {
// Use a previously rendered transparent test shot from the local SCAIL runner.
// No server, model initialization or remote footage is needed for this round trip.
inline int exercise(QString folder) {
    CHECK(QDir::isAbsolutePath(folder));
    const auto source=folder+"/Performance.mp4";
    const auto movie=folder+"/Approved.mov";
    const auto backdrop=folder+"/Background.png";
    const auto projectFile=folder+"/Show.rtp";
    CHECK(QFileInfo::exists(source) && QFileInfo::exists(movie) && !QFileInfo::exists(projectFile));
    QImage bg(1280,720,QImage::Format_RGB32);
    bg.fill(QColor("#243653"));
    CHECK(!QFileInfo::exists(backdrop) && bg.save(backdrop));
    AudioSync sync;
    const std::string doc="<html><body><table><tr><td>SHOT</td><td>ACTION</td><td>SCRIPT</td></tr>"
        "<tr><td>WIDE</td><td>Smile</td><td>Camera check.</td></tr>"
        "<tr><td>CLOSE-UP</td><td>Turn</td><td>Camera check.</td></tr></table></body></html>";
    CHECK(sync.loadScript(doc,"memory://Camera") && sync.isShotScript());
    CHECK(sync.importAudio(source.toStdString()));
    std::vector<SyncClip> takes;
    for(int n:{2,1}) {
        SyncClip c;
        c.character=kShotScriptCharacter;
        c.scriptLineNumber=n;
        c.id=n;
        c.matchState=2;
        c.start=n==1?0.0:0.5;
        c.end=c.start+0.5;
        c.sourceFile=source.toStdString();
        c.transcript="Camera check.";
        takes.push_back(c);
    }
    sync.setClipsForTesting(takes);
    sync.finishCardBuild();
    auto shots=sync.showShots();
    CHECK(shots.size()==2 && shots[0].hasTake && shots[1].hasTake && shots[0].key!=shots[1].key);
    auto &pipeline=sync.pipeline();
    pipeline.background=backdrop.toStdString();
    pipeline.segmentGapSec=0;
    for(size_t i=0;i<shots.size();++i) {
        auto &entry=pipeline.shots[shots[i].key];
        RenderVersion chosen;
        chosen.file=movie.toStdString();
        chosen.trimIn=i==0?0.0:0.5;
        chosen.trimOut=chosen.trimIn+0.5;
        chosen.seed=153;
        chosen.fps=16;
        RenderVersion alternate;
        alternate.file=source.toStdString();
        entry.renders={chosen,alternate};
        entry.chosenRender=0;
        entry.review=ShotReview::Approved;
        entry.reviewedRender=chosen.file;
    }
    Project project;
    project.setName("Show");
    auto timeline=project.timeline();
    CommandStack commands;
    ComfyPanel panel(&sync);
    QString error;
    auto &missing=pipeline.shots.at(shots.back().key).renders[0];
    missing.file=(folder+"/Offline.mov").toStdString();
    const auto before=timeline->trackCount();
    CHECK(panel.assembleIntoTimeline(timeline,&commands,&error)==0);
    CHECK(error.contains("line 2") && !commands.undoCount() && !timeline->duration() && timeline->trackCount()==before);
    missing.file=movie.toStdString();
    error.clear();
    const auto placed=panel.assembleIntoTimeline(timeline,&commands,&error);
    if(placed!=2) std::cerr<<error.toStdString()<<std::endl;
    CHECK(placed==2 && !error.size() && commands.undoCount()==1);
    auto intact=[&](Timeline *cut){
        int audio=0,video=0,backgrounds=0;
        QMap<qint64,quint64> voices,pictures;
        for(size_t i=0;i<cut->trackCount();++i) {
            auto track=cut->track(i);
            for(size_t n=0;n<track->clipCount();++n) {
                auto c=track->clip(n);
                if(auto v=dynamic_cast<VideoClip*>(c)) {
                    if(v->mediaPath()==backdrop.toStdString()) {++backgrounds;continue;}
                    if(v->mediaPath()!=movie.toStdString() || !v->linkId() || v->effects().effectCount()) return false;
                    pictures[c->timelineIn()]=c->linkId();
                    ++video;
                } else if(auto a=dynamic_cast<AudioClip*>(c)) {
                    if(a->mediaPath()!=movie.toStdString() || !a->linkId()) return false;
                    voices[c->timelineIn()]=c->linkId();
                    ++audio;
                } else return false;
                if(c->timelineIn()!=c->sourceIn() || c->duration()!=24000) return false;
            }
        }
        return video==2 && audio==2 && backgrounds>=1 && voices==pictures && voices.size()==2 && cut->duration()==48000;
    };
    CHECK(intact(timeline) && commands.undo() && !timeline->duration() && commands.redo() && intact(timeline));
    ProjectBin bin;
    bin.addMissingFilesToNamedBin({source.toStdWString()},"Original Video",{});
    bin.addMissingFilesToNamedBin({movie.toStdWString()},"Renders",{});
    project.setBinFiles(bin.allFiles());
    project.setBinItems(bin.exportBinItems());
    std::vector<Project::BinFolder> folders;
    for(auto &row:bin.projectFolderState()) folders.push_back({row.name,row.expanded,row.childKeys});
    project.setBinFolders(std::move(folders));
    project.setAudioSyncBlob(sync.serializeToBlob());
    ProjectSerializer serializer;
    CHECK(serializer.saveNew(project,projectFile.toStdWString()));
    auto reopened=serializer.load(projectFile.toStdWString());
    CHECK(reopened && intact(reopened->timeline()) && reopened->binFiles().size()==2);
    AudioSync again;
    CHECK(again.deserializeFromBlob(reopened->audioSyncBlob()));
    auto saved=again.showShots();
    CHECK(saved.size()==2);
    for(const auto &shot:saved) {
        const auto &settings=again.pipelineView().shots.at(shot.key);
        CHECK(shot.hasTake && shot.take.sourceFile==source.toStdString());
        CHECK(settings.chosenRender==0 && settings.renders.size()==2 && settings.reviewFor(settings.activeRender())==ShotReview::Approved);
    }
    std::cout<<"Motion workflow passed, 2 linked shots, 48000 ticks, approved versions and source preserved"<<std::endl;
    return 0;
}
}
