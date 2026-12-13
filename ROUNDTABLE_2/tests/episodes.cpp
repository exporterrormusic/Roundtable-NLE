#include "command/CommandStack.h"
#include "command/LambdaCommand.h"
#include "project/Project.h"
#include "project/AutoSave.h"
#include "../editor/WorkingCopy.h"
#include "project/ProjectSerializer.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/VideoClip.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QTextStream>
#include <stdexcept>

using namespace rt;
namespace {
QByteArray digest(const QString &file) {
    QFile f(file);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!f.open(QIODevice::ReadOnly) || !hash.addData(&f))
        throw std::runtime_error("Cannot read episode for verification");
    return hash.result();
}
void require(bool ok,const char *msg) {
    if(!ok) throw std::runtime_error(msg);
}
void exercise(const QString &file, QTextStream &report) {
    QTemporaryDir temp(QCoreApplication::applicationDirPath()+"/episode-XXXXXX");
    const auto input=temp.filePath("source.rtp"), output=temp.filePath("edited.rtp");
    require(temp.isValid() && QFile::copy(file,input), "Cannot create disposable test copy");
    const auto original=digest(file);
    require(digest(input)==original,"Source changed during copy");
    QString error;
    auto folder=QDir(temp.filePath("projects"));
    auto imported=studio2::makeWorkingCopy(input,folder,error);
    require(!imported.isEmpty() && digest(imported)==original,"Working copy failed");
    auto duplicate=studio2::makeWorkingCopy(input,folder,error);
    require(!duplicate.isEmpty() && imported!=duplicate && digest(imported)==digest(duplicate),"Copy collision");
    ProjectSerializer serializer;
    QElapsedTimer timer;
    timer.start();
    auto project=serializer.load(imported.toStdWString());
    const auto elapsed=timer.elapsed();
    require(project && project->sequenceCount()>0, "Load failed");
    auto current=project->timeline();
    require(current!=nullptr,"Active sequence missing");
    report<<QFileInfo(file).fileName()<<" active ticks "<<current->duration()
          <<", complete seconds "<<current->duration()/48000<<Qt::endl;
    size_t clips=0, tracks=0;
    Clip *edit=nullptr;
    for(size_t s=0; s<project->sequenceCount(); ++s) {
        auto sequence=project->sequence(s);
        tracks+=sequence->trackCount();
        for (size_t t=0; t<sequence->trackCount(); ++t) {
            auto track=sequence->track(t);
            clips+=track->clipCount();
            if(sequence==current) {
                for(size_t n=0;n<track->clipCount();++n) {
                    auto video=dynamic_cast<VideoClip*>(track->clip(n));
                    if(!video) continue;
                    QFileInfo media(QString::fromStdString(video->mediaPath()));
                    if(!QStringList{"mp4","mov","mkv","webm"}.contains(media.suffix().toLower())) continue;
                    report<<"  Video "<<media.fileName()<<" in "<<video->timelineIn()
                          <<" out "<<video->timelineOut()<<" source "<<video->sourceIn()
                          <<" speed "<<video->speed()<<Qt::endl;
                }
            }
            if(!edit && track->clipCount()) edit=track->clip(0);
        }
    }
    report<<QFileInfo(file).fileName()<<"  "<<project->sequenceCount()<<" sequences, "
          <<tracks<<" tracks, "<<clips<<" clips, "<<project->binItems().size()<<" bin items, "
          <<project->audioSyncBlob().size()<<" sync bytes, load "<<elapsed<<" ms. "<<Qt::flush;
    require(edit,"No clips for edit check");
    auto baseline=serializer.serialize(*project);
    auto before=edit->label(), after=before+" [test]";
    auto stack=project->commandStack();
    require(stack!=nullptr,"Command stack unavailable");
    stack->execute(std::make_unique<LambdaCommand>("Test edit",
        [=]{ edit->setLabel(after); },[=]{ edit->setLabel(before); }));
    auto edited=serializer.serialize(*project);
    require(edit->label()==after && baseline!=edited,"Edit not serialized");
    stack->undo();
    require(baseline==serializer.serialize(*project),"Undo changed serialized state");
    stack->redo();
    require(edited==serializer.serialize(*project),"Redo changed serialized state");
    require(serializer.saveNew(*project,output.toStdWString()),"Save failed");
    require(!serializer.saveNew(*project,input.toStdWString()),"saveNew replaced existing project");
    auto reopened=serializer.load(output.toStdWString());
    require(reopened && reopened->sequenceCount()==project->sequenceCount(),"Reopen failed");
    require(project->audioSyncBlob()==reopened->audioSyncBlob(),"Audio sync changed");
    require(edited==serializer.serialize(*reopened),"Reopened project differs from saved state");
    require(original==digest(file) && original==digest(input),"Source hash changed");
    auto longDir=temp.filePath(QString(91,'x')+"/"+QString(92,'y'));
    require(QDir().mkpath(longDir),"Cannot create a deep project directory");
    auto deep=std::filesystem::path((longDir+"/Long episode title.rtp").toStdWString());
    require(deep.native().size()>260 && serializer.saveNew(*project,deep),"Long-path save failed");
    require(!serializer.saveNew(*project,deep),"Long-path collision allowed");
    require(serializer.save(*project,deep),"Long-path replace failed");
    auto deepCopy=serializer.load(deep);
    require(deepCopy && deepCopy->filePath()==deep,"Long-path reopen failed");
    AutoSave autosave;
    autosave.setProject(deepCopy.get());
    require(autosave.saveNow(),"Long-path autosave failed");
    auto recovered=AutoSave::loadLatestAutoSave(deep);
    require(recovered && serializer.serialize(*recovered)==edited,"Long-path recovery differs");
    report<<"PASS"<<Qt::endl;
}
}
int main(int argc,char **argv) {
    QCoreApplication app(argc,argv);
    if (argc!=2) return 2;
    QDir root(app.arguments().at(1));
    QFile out(app.applicationDirPath()+"/compatibility.txt");
    if(!out.open(QIODevice::Truncate|QIODevice::WriteOnly)) return 3;
    QTextStream report(&out);
    int count=0,failed=0;
    for(auto dir : root.entryInfoList(QDir::Dirs|QDir::NoDotAndDotDot|QDir::NoSymLinks)) {
        auto name=QDir(dir.absoluteFilePath()).filePath(dir.fileName()+".rtp");
        if(!QFileInfo(name).isFile()) continue;
        ++count;
        try { exercise(name,report); }
        catch(const std::exception &e){ ++failed; report<<"FAIL "<<e.what()<<Qt::endl; }
    }
    report<<count<<" checked, "<<failed<<" failed"<<Qt::endl;
    return count && !failed ? 0:1;
}
