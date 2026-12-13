#pragma once
#include "../editor/AppendDialog.h"
#include "../editor/TimingWarning.h"
#include "../editor/GraphicPlacement.h"
#include "../preview/lines.h"
#include "timeline/GraphicClip.h"
#include "timeline/SpineClip.h"
#include "panels/project/ProjectBin.h"
#include "panels/timeline/ShotSwitchController.h"
#include "project/ProjectSerializer.h"
#include "project/Project.h"
#include "spine/ShotPreset.h"
#include "command/CommandStack.h"

namespace showtest {
using namespace rt;
#define EXPECT_SHOW(x) do { if(!(x)){ std::cerr<<"Show failure at "<<__LINE__<<" "<<#x<<" "<<sync.lastExportError().toStdString()<<std::endl; return 31; } }while(false)
template<class T> T *find(Timeline *tl,int line) {
    for(size_t t=0;t<tl->trackCount();++t)
        for(size_t n=0;n<tl->track(t)->clipCount();++n) {
            auto c=tl->track(t)->clip(n);
            if(c->syncLine()==line) if(auto found=dynamic_cast<T*>(c)) return found;
        }
    return nullptr;
}
inline int exercise(AudioSync &sync,const QString &folder,const QString &first,const QString &speech) {
    const auto root=QCoreApplication::applicationDirPath();
    const auto show=std::string("ROUNDTABLE TALK");
    const auto close=ShotPresetManager::makeKey(show,"Crown (Close-Up)");
    const auto record=folder+"/Kilo.wav",temp=folder+"/draft.wav";
    const auto original=sync.audioSessions()->current().script->lines.at(1);
    const auto words=QString::fromStdString(original.dialogue);
    bool spoken=false;
    std::thread worker([&]{spoken=temporaryRead(words,temp,-2) && temporaryRead(words,record,1);});
    worker.join();
    review::Read draft,voice;
    draft.path=temp; voice.path=record;
    EXPECT_SHOW(spoken && draft.load() && voice.load());
    auto pinned=review::voice::pin(folder+"/TimingVoices",temp,original);
    EXPECT_SHOW(!pinned.isEmpty());
    ShotPresetManager manager;
    EXPECT_SHOW(manager.scan((root+"/assets/presets/shots").toStdWString())>0);
    EXPECT_SHOW(manager.load(close) && manager.resolveDefaultShot("CROWN",show) && manager.resolveDefaultShot("KILO",show));
    Project project;
    project.setName("Show");
    project.setShow(show);
    auto tl=project.timeline();
    CommandStack history;
    sync.setCommandStack(&history);
    sync.setShotPresetManager(&manager);
    sync.setCurrentShow(show);
    auto disconnect=qScopeGuard([&]{sync.setCommandStack(nullptr);sync.setShotPresetManager(nullptr);history.clear();});
    auto takes=sync.audioSessions()->current().clips;
    std::erase_if(takes,[](auto &c){return c.scriptLineNumber!=1;});
    EXPECT_SHOW(takes.size()==1);
    takes[0].matchState=2;
    takes[0].start+=.02;
    takes[0].end-=.02;
    sync.setClipsForTesting(takes);
    sync.finishCardBuild();
    EXPECT_SHOW(sync.exportToTimeline(tl)==1);
    auto speaker=find<SpineClip>(tl,1);
    EXPECT_SHOW(speaker && speaker->shotName()==ShotPresetManager::makeKey(show,"Crown (Default)"));
    const auto group=speaker->groupId();
    const auto firstId=find<AudioClip>(tl,1)->id();
    const auto boundary=tl->duration();
    sync.setProperty(studio2::TimingRole,QVariantMap{{"file",pinned},{"line",2},{"text",words},{"seconds",draft.seconds}});
    EXPECT_SHOW(sync.exportToTimeline(tl)==1);
    sync.setProperty(studio2::TimingRole,{});
    EXPECT_SHOW(find<SpineClip>(tl,2) && find<AudioClip>(tl,2) && studio2::timingReads(*tl,0,0).size()==1);
    const auto secondId=find<AudioClip>(tl,2)->id();
    const auto secondShot=find<SpineClip>(tl,2)->id();
    ShotSwitchController switcher({[&]{return tl;},[&](uint64_t id){return id==tl->id()?tl:nullptr;},
        [&]{return &history;},[&]{return &manager;},[]{},[]{},[](Clip*,Track*){}});
    switcher.apply(group,close);
    auto custom=find<SpineClip>(tl,1);
    EXPECT_SHOW(custom && custom->shotName()==close);
    custom->setAnimationName("angry");
    custom->setLabel("Crown - angry");
    auto shotId=custom->id();
    auto title=std::make_unique<GraphicClip>();
    auto text=std::make_unique<TextLayer>();
    text->setText("STUDIO CHECK");
    text->setFontSize(54);
    title->addLayer(std::move(text));
    title->setLabel("Studio title");
    title->setTimelineIn(12000);
    title->setDuration(72000);
    auto titleId=title->id();
    // Track zero is composited last. Keep the graphic above every preset layer.
    const auto beforeTitle=tl->trackCount();
    studio2::insertGraphic(*tl,&history,std::move(title));
    EXPECT_SHOW(tl->trackCount()==beforeTitle+1 && tl->track(0)->clip(0)->id()==titleId);
    for(int attempt=0;attempt<2;++attempt) {
        EXPECT_SHOW(history.undo() && tl->trackCount()==beforeTitle);
        EXPECT_SHOW(history.redo() && tl->trackCount()==beforeTitle+1 &&
            tl->track(0)->clipCount()==1 && tl->track(0)->clip(0)->id()==titleId);
    }
    ProjectBin bin;
    auto saveBin=[&]{
        project.setBinFiles(bin.allFiles());
        project.setBinItems(bin.exportBinItems());
        std::vector<Project::BinFolder> folders;
        for(auto &item:bin.projectFolderState()) folders.push_back({item.name,item.expanded,item.childKeys});
        project.setBinFolders(std::move(folders));
        project.setAudioSyncBlob(sync.serializeToBlob());
    };
    bin.addMissingFilesToNamedBin({first.toStdWString()},"Raw Audio",{});
    saveBin();
    ProjectSerializer io;
    const auto initial=folder+"/Rough.rtp";
    EXPECT_SHOW(io.saveNew(project,initial.toStdWString()));
    auto reopened=io.load(initial.toStdWString());
    EXPECT_SHOW(reopened && sync.deserializeFromBlob(reopened->audioSyncBlob()));
    history.clear();
    tl=reopened->timeline();
    auto kept=[&](Timeline *cut){
        auto c=find<SpineClip>(cut,1);
        auto k=find<SpineClip>(cut,2);
        auto a=find<AudioClip>(cut,1);
        auto b=find<AudioClip>(cut,2);
        auto g=find<GraphicClip>(cut,-1);
        auto t=g && g->layerCount()==1?dynamic_cast<TextLayer*>(g->layer(0)):nullptr;
        return cut->track(0)->clipCount()==1 && cut->track(0)->clip(0)==g &&
            c && c->id()==shotId && c->shotName()==close && c->animationName()=="angry" &&
            k && k->id()==secondShot && k->timelineIn()==boundary && a && a->id()==firstId &&
            b && b->id()==secondId && b->timelineIn()==boundary && k->duration()==b->duration() &&
            t && t->text()=="STUDIO CHECK" && g->id()==titleId && g->timelineIn()==12000 && g->duration()==72000;
    };
    EXPECT_SHOW(kept(tl) && studio2::timingReads(*tl,0,0).size()==1);
    auto revision="CROWN: "+speech.toStdString()+"\nKILO: This line is still pending.\nKILO: "+original.dialogue+"\n";
    EXPECT_SHOW(sync.loadScript(revision,"memory://Speech"));
    EXPECT_SHOW(sync.audioSessions()->current().script->lines.size()==3);
    if(sync.audioSessions()->current().audioPaths.empty()) EXPECT_SHOW(sync.importAudio(first.toStdString()));
    EXPECT_SHOW(sync.importAudio(record.toStdString()));
    SyncClip replacement;
    replacement.id=201;
    replacement.character="KILO";
    replacement.scriptLineNumber=3;
    replacement.sourceFile=record.toStdString();
    replacement.start=0.01;
    replacement.end=voice.seconds-.01;
    replacement.matchState=2;
    replacement.transcript=original.dialogue;
    takes.push_back(replacement);
    sync.setClipsForTesting(takes);
    sync.finishCardBuild();
    auto revised=sync.audioSessions()->current().script.get();
    const studio2::DialogueLinks revisedLinks(*tl,revised);
    EXPECT_SHOW(revisedLinks.tagged.size()==2 && revisedLinks.target(2)<0 && revisedLinks.target(3)==2);
    auto duplicate=*revised;
    duplicate.lines[1].dialogue=original.dialogue;
    EXPECT_SHOW(studio2::DialogueLinks(*tl,&duplicate).target(3)<0);
    sync.setProperty(studio2::AppendRole,QVariantList{3});
    sync.setProperty(studio2::RetakeRole,true);
    EXPECT_SHOW(sync.exportToTimeline(tl)==1);
    EXPECT_SHOW(kept(tl) && studio2::timingReads(*tl,0,0).empty());
    EXPECT_SHOW(history.undo() && kept(tl) && studio2::timingReads(*tl,0,0).size()==1);
    EXPECT_SHOW(history.redo() && kept(tl) && studio2::timingReads(*tl,0,0).empty());
    bin.addMissingFilesToNamedBin({first.toStdWString(),record.toStdWString()},"Raw Audio",{});
    saveBin();
    reopened->setBinFiles(project.binFiles());
    reopened->setBinItems(project.binItems());
    reopened->setBinFolders(project.binFolders());
    reopened->setAudioSyncBlob(project.audioSyncBlob());
    auto final=folder+"/Show.rtp";
    EXPECT_SHOW(io.saveNew(*reopened,final.toStdWString()));
    auto last=io.load(final.toStdWString());
    EXPECT_SHOW(last && kept(last->timeline()) && !find<AudioClip>(last->timeline(),3));
    EXPECT_SHOW(last->binFiles().size()==2 && last->binFolders().size()==1 &&
        last->binFolders().front().name=="Raw Audio" && last->binFolders().front().childKeys.size()==2);
    EXPECT_SHOW(sync.deserializeFromBlob(last->audioSyncBlob()) && sync.audioSessions()->current().script->lines.size()==3);
    EXPECT_SHOW(studio2::timingReads(*last->timeline(),0,0).empty());
    auto current=sync.audioSessions()->current().script.get();
    const studio2::DialogueLinks savedLinks(*last->timeline(),current);
    EXPECT_SHOW(savedLinks.target(3)==2 && savedLinks.target(2)<0 && savedLinks.target(1)==1);
    auto wrong=takes;
    wrong.back().scriptLineNumber=2;
    sync.setClipsForTesting(wrong);
    sync.finishCardBuild();
    sync.setProperty(studio2::AppendRole,QVariantList{2});
    auto depth=history.undoCount();
    EXPECT_SHOW(!sync.exportToTimeline(last->timeline()) && history.undoCount()==depth && kept(last->timeline()));
    EXPECT_SHOW(sync.lastExportError().contains("dialogue changed"));
    std::cout<<"Show round trip passed, "<<last->timeline()->duration()<<" ticks, second voice at "<<boundary<<std::endl;
    return 0;
}
#undef EXPECT_SHOW
}
