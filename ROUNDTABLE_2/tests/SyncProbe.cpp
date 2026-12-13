#include "../editor/AppendDialog.h"
#include "SeekCheck.h"
#include "../editor/Collect.h"
#include "../editor/TimingWarning.h"
#include "../editor/Editor.h"
#include "../preview/sourceSidebar.h"
#include "../preview/lines.h"
#include "AudioMixdown.h"
#include "Settings.h"
#include "command/CommandStack.h"
#include "timeline/VideoClip.h"
#include "panels/project/ProjectBin.h"
#include "ai/Transcriber.h"
#include <QtWidgets>
#include <QTest>
#include <cmath>
#include <iostream>
using namespace rt;
#define CHECK(expr) do { if(!(expr)) { std::cerr<<"Failed at "<<__LINE__<<": "<<#expr<<std::endl; return 1; } } while(false)

#include "MotionRoundTrip.h"
int main(int argc, char **argv) {
    QApplication app(argc,argv);
    if(app.arguments().value(1)=="--check-frames") return studio2::checkFrames(app.arguments().value(2));
    QTemporaryDir temporary(app.applicationDirPath()+"/sync-XXXXXX");
    CHECK(temporary.isValid());
    const auto previousDirectory=QDir::currentPath();
    auto restoreDirectory=qScopeGuard([&]{QDir::setCurrent(previousDirectory);});
    QDir::setCurrent(temporary.path());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    for(auto scope : {QSettings::UserScope,QSettings::SystemScope})
        QSettings::setPath(QSettings::IniFormat,scope,temporary.path());
    if(app.arguments().value(1)=="--motion-show") return motiontest::exercise(app.arguments().value(2));
    // Optional relocation check using a newly copied editor, isolated from the
    // harness working directory and from any registered project directories.
    if(app.arguments().value(1)=="--audit-media") {
        auto root=QFileInfo(app.arguments().value(2)).canonicalFilePath();
        auto source=QFileInfo(app.arguments().value(3)).canonicalFilePath();
        CHECK(!root.isEmpty() && !source.isEmpty() && QFileInfo(root+"/Roundtable2.exe").isFile());
        CHECK(QDir::setCurrent(root));
        auto restore=qScopeGuard([&]{QDir::setCurrent(temporary.path());});
        studio2::CollectProgress progress;
        studio2::Collection plan;
        CHECK(plan.prepare(root,source,progress));
        std::cout<<"Media files "<<plan.parts.size()<<" bytes "<<plan.bytes
                 <<" unresolved "<<plan.missing.size()<<std::endl;
        for(auto path:plan.missing.mid(0,8))
            std::cout<<"Unresolved "<<QFileInfo(path).fileName().toStdString()<<std::endl;
        if(!app.arguments().contains("--publish")) return plan.missing.empty()?0:2;
        CHECK(root.contains("/validation/moved-") && !plan.parts.empty());
        CHECK(plan.bytes<qint64(50)*1024*1024*1024);
        auto dest=plan.publish(progress);
        if(dest.isEmpty()) std::cerr<<plan.error.toStdString()<<std::endl;
        CHECK(!dest.isEmpty() && studio2::hashFile(source)==plan.fingerprint);
        studio2::Collection verify;
        CHECK(verify.prepare(root,dest,progress));
        CHECK(verify.missing==plan.missing && verify.parts.size()==plan.parts.size());
        for(auto &part:verify.parts)
            CHECK(part.source.startsWith(root+"/"+plan.relative+"/Media/",Qt::CaseInsensitive));
        std::cout<<"Verified local references "<<verify.parts.size()<<std::endl;
        return verify.missing.empty()?0:2;
    }
    auto ini=appSettings();
    const auto key="ComfyUI/launcher";
    studio2::discoverLocalRuntimes(ini,temporary.path());
    CHECK(!ini.contains(key));
    const auto pack=temporary.filePath("runtimes/ComfyUI_windows_portable");
    for (const auto &file : {"python_embeded/python.exe","run_nvidia_gpu.bat","ComfyUI/main.py"}) {
        auto path=pack+"/"+file;
        CHECK(QDir().mkpath(QFileInfo(path).absolutePath()));
        CHECK(QFile(path).open(QIODevice::WriteOnly));
    }
    studio2::discoverLocalRuntimes(ini,temporary.path());
    CHECK(QFileInfo(ini.value(key).toString()).isFile() && QDir::isRelativePath(ini.value(key).toString()));
    ini.setValue(key,"custom.bat");
    studio2::discoverLocalRuntimes(ini,temporary.path());
    CHECK(ini.value(key).toString()=="custom.bat");

    const auto h3Key="ComfyUI/h3Launcher";
    CHECK(!ini.contains(h3Key));
    const auto h3Pack=temporary.filePath("runtimes/MiniMaxH3");
    for(const auto &file:{"ComfyUI/main.py","run_h3.bat","python/Scripts/python.exe"}) {
        auto path=h3Pack+"/"+file;
        CHECK(QDir().mkpath(QFileInfo(path).absolutePath()));
        CHECK(QFile(path).open(QIODevice::WriteOnly));
    }
    studio2::discoverLocalRuntimes(ini,temporary.path());
    CHECK(ini.value(key).toString()=="custom.bat");
    CHECK(ini.value(h3Key).toString()=="runtimes/MiniMaxH3/run_h3.bat");
    CHECK(QFile::remove(h3Pack+"/ComfyUI/main.py"));
    studio2::discoverLocalRuntimes(ini,temporary.path());
    CHECK(!ini.contains(h3Key));
    const auto wav=temporary.filePath("Retake.wav");
    MixdownResult data;
    data.channels=1;
    data.sampleRate=48000;
    data.duration=6;
    data.totalFrames=6*48000;
    data.samples.resize(data.totalFrames);
    for(int i=0;i<data.totalFrames;i++) data.samples[i]=.12f*std::sin(i*.027);
    CHECK(AudioMixdown::writeWav(data,wav.toStdWString()));

    Timeline timeline;
    auto locked=timeline.addVideoTrack("Original title");
    auto original=std::make_unique<VideoClip>();
    original->setLabel("Custom graphic");
    original->setTimelineIn(48000);
    original->setDuration(96000);
    locked->addClip(std::move(original));
    locked->setLocked(true);
    auto voice=timeline.addAudioTrack("Retakes - Crown");
    voice->setLocked(true);
    CommandStack commands;
    AudioSync sync;
    auto drawer=sync.findChild<QWidget*>("AudioSidePanel");
    CHECK(drawer);
    auto tools=drawer->findChild<QStackedWidget*>();
    CHECK(tools);
    auto oldList=tools->widget(2)->findChild<QListWidget*>();
    CHECK(oldList);
    auto pinned=new review::SourceSidebar(&sync,tools);
    sync.layout()->addWidget(pinned);
    auto visibleList=pinned->findChild<QListWidget*>("SharedRecordings");
    CHECK(visibleList);
    CHECK(sync.loadScript("CROWN: First line.\nCHIME: Unconfirmed.\nCROWN: New ending.\n","memory://Script"));
    sync.importAudio(wav.toStdString());
    auto second=temporary.filePath("A.wav");
    CHECK(QFile::copy(wav,second));
    sync.importAudio(second.toStdString());
    {
        const auto a=temporary.filePath("cut.rtp");
        const auto root=temporary.filePath("Portable test");
        CHECK(QDir().mkpath(root+"/external"));
        auto other=root+"/external/Retake.wav";
        CHECK(QFile::copy(wav,other));
        Project savedEpisode;
        savedEpisode.setName("cut");
        savedEpisode.setBinFiles({wav.toStdWString(),other.toStdWString()});
        savedEpisode.setAudioSyncBlob(sync.serializeToBlob());
        auto add=[&](Timeline *tl,const QString &file) {
            auto c=std::make_unique<AudioClip>(file.toStdString());
            c->setDuration(24000);
            tl->addAudioTrack("source")->addClip(std::move(c));
        };
        add(savedEpisode.timeline(),wav);
        add(savedEpisode.addSequence("Alt"),other);
        ProjectSerializer io;
        CHECK(io.saveNew(savedEpisode,a.toStdWString()));
        auto before=studio2::hashFile(a);
        studio2::Collection plan;
        studio2::CollectProgress progress;
        CHECK(plan.prepare(root,a,progress));
        CHECK(plan.parts.size()==3 && plan.missing.empty());
        {
            studio2::Collection probe;
            probe.source=a;
            probe.root=root;
            probe.relative="projects/Probe";
            CHECK(QDir().mkpath(root+"/assets/backgrounds"));
            CHECK(QFile::copy(wav,root+"/assets/backgrounds/Table.png"));
            auto bare=probe.map("Table");
            CHECK(bare.startsWith("projects/Probe/Media/") && bare.endsWith("/Table.png"));
            CHECK(probe.map("Table.png")==bare && probe.map("assets/backgrounds/Table.png")==bare);
            CHECK(probe.map("<adjustments>/Timing.adj")=="<adjustments>/Timing.adj");
            CHECK(probe.parts.size()==1 && probe.missing.isEmpty());
            CHECK(probe.map("external/Table.png")=="external/Table.png");
            CHECK(probe.missing==QStringList{"external/Table.png"});
        }
        auto done=plan.publish(progress);
        CHECK(!done.isEmpty() && before==studio2::hashFile(a));
        CHECK(plan.publish(progress).isEmpty());
        auto moved=root+" moved";
        CHECK(QDir().rename(root,moved));
        auto clone=io.load((moved+"/"+plan.relative+"/cut - Collected.rtp").toStdWString());
        CHECK(clone && clone->sequenceCount()==2);
        QSet<QString> takes;
        for(size_t i=0;i<2;i++) {
            auto tl=clone->sequence(i);
            auto clip=dynamic_cast<AudioClip*>(tl->track(tl->trackCount()-1)->clip(0));
            CHECK(clip);
            auto filename=QString::fromStdString(clip->mediaPath());
            CHECK(QDir::isRelativePath(filename) && QFileInfo(filename).fileName()=="Retake.wav");
            CHECK(studio2::hashFile(moved+"/"+filename)==studio2::hashFile(wav));
            takes.insert(filename);
        }
        CHECK(takes.size()==2);
        auto audio=AudioSync::decodeBlob(clone->audioSyncBlob());
        CHECK(audio);
        AudioSessionStore local;
        local.install(std::move(*audio));
        CHECK(local.current().audioPaths.size()==2);
        for(const auto &file:local.current().audioPaths)
            CHECK(QFileInfo::exists(moved+"/"+QString::fromStdString(file)));
        studio2::Collection again;
        CHECK(again.prepare(root,a,progress));
        CHECK(again.missing.contains(other));
        progress.cancel=true;
        CHECK(again.publish(progress).isEmpty() && !QFileInfo::exists(root+"/"+again.relative));
    }
    QTest::qWait(40);
    CHECK(visibleList->count()==2 && oldList->count()==2);
    for (int i=0;i<2;i++) {
        visibleList->setCurrentRow(i);
        CHECK(oldList->currentItem());
        CHECK(oldList->currentItem()->text()==visibleList->currentItem()->data(Qt::UserRole).toString());
        CHECK(oldList->itemWidget(oldList->currentItem())==nullptr);
        CHECK(visibleList->itemWidget(visibleList->currentItem())!=nullptr);
    }
    std::vector<SyncClip> lines;
    for(int n:{3,2,1}) {
        SyncClip clip;
        clip.id=n;
        clip.scriptLineNumber=n;
        clip.character=n==2?"CHIME":"CROWN";
        clip.matchState=n==2?1:2;
        clip.sourceFile=wav.toStdString();
        clip.start=n;
        clip.end=n+0.5;
        lines.push_back(clip);
    }
    sync.setClipsForTesting(lines);
    sync.finishCardBuild();
    sync.setCommandStack(&commands);
    sync.setProperty(studio2::AppendRole,QVariantList{2});
    CHECK(sync.exportToTimeline(&timeline)==0 && commands.undoCount()==0);
    sync.setProperty(studio2::AppendRole,QVariantList{3,1});
    CHECK(sync.exportToTimeline(&timeline)==2);
    CHECK(commands.undoCount()==1);
    auto intact=[&] {
        return timeline.track(0)->isLocked() && timeline.track(0)->clipCount()==1 &&
               timeline.track(0)->clip(0)->label()=="Custom graphic" &&
               timeline.track(0)->clip(0)->timelineIn()==48000 &&
               timeline.track(1)->isLocked() && timeline.track(1)->clipCount()==0;
    };
    CHECK(intact() && timeline.trackCount()==3);
    auto appended=timeline.track(2);
    CHECK(appended->clipCount()==2);
    CHECK(appended->clip(0)->sourceIn()==48000 && appended->clip(1)->sourceIn()==144000);
    CHECK(appended->clip(0)->timelineIn()==144000 && appended->clip(1)->timelineIn()==168000);
    CHECK(studio2::linkedLines(timeline).empty());
    CHECK(commands.undo() && intact() && timeline.trackCount()==2);
    CHECK(commands.redo() && intact() && timeline.trackCount()==3);
    sync.setProperty(studio2::AppendRole,QVariantList{3});
    CHECK(sync.exportToTimeline(&timeline)==1 && timeline.trackCount()==3);
    CHECK(timeline.track(2)->clip(2)->timelineIn()==192000);
    CHECK(commands.undo() && timeline.track(2)->clipCount()==2);

    // Add a later recording without changing earlier clips or creating duplicates.
    {
        Timeline continuation;
        CommandStack additions;
        sync.setCommandStack(&additions);
        sync.setProperty(studio2::NewLinesRole,true);
        sync.setProperty(studio2::AppendRole,QVariantList{1});
        CHECK(sync.exportToTimeline(&continuation)==1);
        auto first=continuation.track(0)->clip(0)->id();
        auto end=continuation.duration();
        CHECK(!sync.exportToTimeline(&continuation) && additions.undoCount()==1);
        bool replacing=false;
        QTimer::singleShot(0,[&]{
            auto dialog=qobject_cast<QDialog*>(app.activeModalWidget());
            if(dialog) dialog->accept();
        });
        auto remaining=studio2::chooseAppend(sync,continuation,replacing,true);
        CHECK(remaining.size()==1 && remaining.front().toInt()==3);
        sync.setProperty(studio2::AppendRole,remaining);
        CHECK(sync.exportToTimeline(&continuation)==1);
        CHECK(continuation.track(0)->clipCount()==2 && continuation.track(0)->clip(0)->id()==first &&
              continuation.track(0)->clip(1)->timelineIn()==end && continuation.track(0)->clip(1)->syncLine()==3);
        CHECK(additions.undo() && continuation.duration()==end && additions.redo());
        sync.setProperty(studio2::NewLinesRole,{});
        sync.setProperty(studio2::RetakeRole,true);
        CHECK(sync.exportToTimeline(&continuation)==1);
        sync.setProperty(studio2::RetakeRole,{});
        sync.setCommandStack(&commands);
    }

    // A replacement spans an existing custom shot and ripples the next
    // linked performance without touching the unconfirmed line or clip IDs.
    Timeline linked;
    auto visuals=linked.addVideoTrack("Custom shots");
    auto shot=std::make_unique<VideoClip>();
    shot->setSyncLine(1);
    shot->setTimelineIn(24000);
    shot->setDuration(48000);
    shot->setLabel("Expression changed by editor");
    shot->setGroupId(77);
    auto shotId=shot->id();
    visuals->addClip(std::move(shot));
    auto spoken=linked.addAudioTrack("CROWN");
    for(int n:{1,3}) {
        auto ac=std::make_unique<AudioClip>(second.toStdString());
        ac->setTimelineIn(n==1?24000:72000);
        ac->setDuration(48000);
        ac->setLabel("Edited performance");
        ac->setSyncLine(n);
        spoken->addClip(std::move(ac));
    }
    auto firstId=spoken->clip(0)->id();
    sync.setProperty(studio2::RetakeRole,true);
    sync.setProperty(studio2::AppendRole,QVariantList{1});
    auto count=commands.undoCount();
    const int updated=sync.exportToTimeline(&linked);
    if(!updated) std::cerr<<sync.lastExportError().toStdString()<<std::endl;
    CHECK(updated==1 && commands.undoCount()==count+1);
    auto changed=[&] {
        auto a=static_cast<AudioClip*>(linked.track(1)->clip(0));
        auto video=linked.track(0)->clip(0);
        return a->id()==firstId && a->label()=="Edited performance" && a->sourceIn()==48000 &&
               a->timelineIn()==24000 && a->duration()==24000 && a->mediaPath()==wav.toStdString() &&
               video->id()==shotId && video->groupId()==77 && video->duration()==24000 &&
               video->label()=="Expression changed by editor" && linked.track(1)->clip(1)->timelineIn()==48000 &&
               static_cast<AudioClip*>(linked.track(1)->clip(1))->mediaPath()==second.toStdString();
    };
    CHECK(changed());
    // Drive the actual review dialog. Line 1 has just been replaced, line 3
    // differs. Searching and selecting changes must not silently include 1.
    bool reviewed=false,replace=true;
    QTimer::singleShot(100,[&]{
        auto dialog=qobject_cast<QDialog*>(app.activeModalWidget());
        if(!dialog) return;
        auto list=dialog->findChild<QListWidget*>();
        auto field=dialog->findChild<QLineEdit*>();
        auto bar=dialog->findChild<QDialogButtonBox*>();
        if(list && field && bar && list->count()==2) {
            auto first=list->item(0),last=list->item(1);
            if(first->data(Qt::UserRole).toInt()!=1) std::swap(first,last);
            first->setCheckState(Qt::Checked);
            field->setText(QFileInfo(second).fileName());
            for(auto button:bar->buttons())
                if(button->text()=="Check changed") button->click();
            reviewed=first->isHidden() && !last->isHidden() &&
                first->checkState()==Qt::Unchecked && last->checkState()==Qt::Checked &&
                first->text().contains("Same take") && last->text().contains("Edited performance") &&
                last->text().contains("At 1.000 s") && last->text().contains("3.000–3.500 s") &&
                last->text().contains(QFileInfo(wav).fileName());
            if(!reviewed) std::cerr<<first->text().toStdString()<<" / "<<last->text().toStdString()<<std::endl;
        }
        dialog->reject();
    });
    CHECK(studio2::chooseAppend(sync,linked,replace).isEmpty() && reviewed && changed());
    CHECK(commands.undo() && linked.track(1)->clip(0)->duration()==48000 &&
          linked.track(0)->clip(0)->duration()==48000 && linked.track(1)->clip(1)->timelineIn()==72000);
    CHECK(commands.redo() && changed() && commands.undo());
    auto rejected=[&] {
        return !sync.exportToTimeline(&linked) && commands.undoCount()==count &&
               linked.track(0)->clip(0)->duration()==48000 && linked.track(1)->clip(1)->timelineIn()==72000;
    };
    linked.track(0)->setLocked(true);
    CHECK(rejected());
    linked.track(0)->setLocked(false);
    linked.addMarker(73000,"Music cue");
    CHECK(rejected());
    linked.removeMarker(0);
    auto title=std::make_unique<VideoClip>();
    title->setTimelineIn(85000);
    title->setDuration(48000);
    linked.track(0)->addClip(std::move(title));
    CHECK(rejected());
    // Equal-length replacement is safe even with unrelated graphics.
    sync.setProperty(studio2::AppendRole,QVariantList{3});
    linked.track(1)->clip(1)->setDuration(24000);
    CHECK(sync.exportToTimeline(&linked)==1 && linked.track(0)->clip(1)->timelineIn()==85000);
    CHECK(commands.undo());
    sync.setProperty(studio2::AppendRole,QVariantList{1,3});
    CHECK(rejected());
    sync.setProperty(studio2::AppendRole,{});
    sync.setProperty(studio2::RetakeRole,{});

    const auto userData=temporary.filePath("portable");
    const auto showPath=userData+"/projects/episode/episode.rtp";
    const auto folder=review::voice::projectFolder(userData,showPath);
    const auto otherFolder=review::voice::projectFolder(userData,userData+"/projects/another.rtp");
    CHECK(!folder.isEmpty() && otherFolder!=folder);
    const auto &session=sync.audioSessions()->current();
    CHECK(session.script && session.script->lines.size()>=3);
    auto missing=session.script->lines[1];
    const auto cacheKey=review::voice::key("Script",missing);
    auto rewritten=missing;
    rewritten.dialogue+=" Revised";
    CHECK(cacheKey!=review::voice::key("Script",rewritten));
    const auto draftFile=folder+"/"+cacheKey+".wav";
    auto recording=temporary.filePath("speech.wav");
    // As in the editor, SAPI runs on a worker with its own COM apartment.
    bool spoke=false;
    auto worker=std::unique_ptr<QThread>(QThread::create([&]{
        spoke=temporaryRead("Timing test for a missing line.",recording,0);
    }));
    worker->start();
    worker->wait();
    CHECK(spoke);
    CHECK(review::voice::save(draftFile,review::voice::audio(recording)));
    review::Read read;
    read.path=draftFile;
    CHECK(read.load() && read.seconds>.1 && !read.peaks.isEmpty());
    auto pinnedFile=review::voice::pin(folder,draftFile,missing);
    CHECK(!pinnedFile.isEmpty() && pinnedFile!=draftFile && pinnedFile==review::voice::pin(folder,draftFile,missing));
    CHECK(review::voice::matchesLine(pinnedFile,session.script.get(),missing.lineNumber));
    CHECK(!review::voice::matchesLine(pinnedFile,session.script.get(),missing.lineNumber+1));
    const auto revisedFile=review::voice::pin(folder,draftFile,rewritten);
    CHECK(!revisedFile.isEmpty() && revisedFile!=pinnedFile);
    CHECK(!review::voice::matchesLine(revisedFile,session.script.get(),missing.lineNumber));
    CHECK(review::voice::save(draftFile,review::voice::audio(wav)));
    CHECK(review::voice::audio(pinnedFile)==review::voice::audio(recording));

    Timeline timing;
    QVariantMap request{{"file",pinnedFile},{"text",QString::fromStdString(missing.dialogue)},
                        {"line",missing.lineNumber},{"seconds",read.seconds}};
    sync.setProperty(studio2::TimingRole,request);
    CHECK(!sync.exportToTimeline(&timing)); // Even an unconfirmed match has priority.
    // A candidate can still carry a line number after losing its match.
    // Zero score must never leave the primary waveform index unset.
    lines[1].confidence=0;
    lines[1].matchState=0;
    sync.setClipsForTesting(lines);
    sync.finishCardBuild();
    auto beforeTiming=sync.audioSessions()->serializeToBlob();
    CHECK(sync.exportToTimeline(&timing)==1);
    CHECK(timing.trackCount()==1 && timing.track(0)->clip(0)->syncLine()==2);
    CHECK(timing.track(0)->clip(0)->label().starts_with("[Temp voice]"));
    CHECK(studio2::timingReads(timing,0,0).size()==1);
    CHECK(studio2::timingReads(timing,timing.duration()/48000.0,0).isEmpty());
    {
        auto audio=static_cast<AudioClip*>(timing.track(0)->clip(0));
        const auto label=audio->label();
        audio->setLabel("Renamed for review");
        studio2::Collection collector;
        collector.source=showPath;
        collector.root=userData;
        collector.relative="projects/renamed";
        const auto remapped=collector.map(pinnedFile);
        CHECK(remapped.contains("/TimingVoices/") && remapped.startsWith("projects/renamed/Media/"));
        audio->setMediaPath(remapped.toStdString());
        CHECK(studio2::timingReads(timing,0,0).size()==1);
        audio->setMediaPath(("Media/0001/"+QFileInfo(pinnedFile).fileName()).toStdString());
        CHECK(studio2::timingReads(timing,0,0).size()==1);
        audio->setMediaPath(wav.toStdString());
        CHECK(studio2::timingReads(timing,0,0).isEmpty());
        audio->setMediaPath(pinnedFile.toStdString());
        audio->setLabel(label);
    }
    timing.track(0)->clip(0)->setEnabled(false);
    CHECK(studio2::timingReads(timing,0,0).isEmpty());
    timing.track(0)->clip(0)->setEnabled(true);
    CHECK(!sync.exportToTimeline(&timing)); // Refuse duplicate links.
    CHECK(beforeTiming==sync.audioSessions()->serializeToBlob());
    sync.setProperty(studio2::TimingRole,{});
    auto id=timing.track(0)->clip(0)->id();
    lines[1].matchState=2;
    sync.setClipsForTesting(lines);
    sync.finishCardBuild();
    sync.setProperty(studio2::AppendRole,QVariantList{2});
    sync.setProperty(studio2::RetakeRole,true);
    static_cast<AudioClip*>(timing.track(0)->clip(0))->setMediaPath(revisedFile.toStdString());
    auto depth=commands.undoCount();
    CHECK(sync.exportToTimeline(&timing)==0 && commands.undoCount()==depth);
    CHECK(sync.lastExportError().contains("earlier script revision"));
    CHECK(static_cast<AudioClip*>(timing.track(0)->clip(0))->mediaPath()==revisedFile.toStdString());
    static_cast<AudioClip*>(timing.track(0)->clip(0))->setMediaPath(pinnedFile.toStdString());
    CHECK(sync.exportToTimeline(&timing)==1);
    auto take=static_cast<AudioClip*>(timing.track(0)->clip(0));
    CHECK(take->id()==id && take->mediaPath()==wav.toStdString() && take->duration()==24000);
    CHECK(!take->label().starts_with("[Temp voice]"));
    CHECK(studio2::timingReads(timing,0,0).isEmpty());
    CHECK(commands.undo() && timing.track(0)->clip(0)->label().starts_with("[Temp voice]"));
    CHECK(commands.redo() && timing.track(0)->clip(0)->id()==id);
    std::cout<<"Windows speech, draft isolation, placement and linked replacement passed."<<std::endl;

    ProjectBin bin;
    const auto file=std::filesystem::path(wav.toStdWString());
    bin.addMissingFilesToNamedBin({file,file},"VO",{});
    bin.addMissingFilesToNamedBin({file},"Raw Audio",{});
    auto tree=bin.findChild<QTreeWidget*>();
    CHECK(tree && tree->topLevelItemCount()==1 && tree->topLevelItem(0)->text(0)=="VO");
    const auto raw=temporary.filePath("Source.wav");
    CHECK(QFile::copy(wav,raw));
    for(int i=0;i<2;i++) bin.addMissingFilesToNamedBin({file,raw.toStdWString()},"Raw Audio",{});
    CHECK(tree->topLevelItemCount()==2);
    for(auto name:{"VO","Raw Audio"}) {
        const auto items=tree->findItems(name,Qt::MatchExactly);
        CHECK(items.size()==1 && items.first()->childCount()==1);
    }
    qInfo()<<"Append, undo, redo, locked tracks, source bin and runtime discovery passed.";
    return 0;
}
