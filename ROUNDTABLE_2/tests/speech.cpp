#include "panels/audio/AudioSync.h"
#include "ai/Transcriber.h"
#include "QtHelpers.h"
#include "../preview/sourceSidebar.h"
#include <QtWidgets>
#include <iostream>
#include <thread>

bool temporaryRead(const QString &, const QString &, int);

#include "ShowRoundTrip.h"

int main(int argc,char **argv) {
    QApplication app(argc,argv);
    auto previous=QDir::currentPath();
    QTemporaryDir temp;
    auto restore=qScopeGuard([&]{QDir::setCurrent(previous);});
    if(!temp.isValid() || !QDir::setCurrent(temp.path())) return 1;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    for(auto scope:{QSettings::SystemScope,QSettings::UserScope})
        QSettings::setPath(QSettings::IniFormat,scope,temp.path());
    auto appRoot=QCoreApplication::applicationDirPath();
    if(QDir(rt::findProjectRoot())!=QDir(appRoot) ||
       !QFileInfo::exists(appRoot+"/models/ggml-small.bin") ||
       !QFileInfo::exists(appRoot+"/models/ggml-silero-v6.2.0.bin")) return 2;
    auto fixture=app.arguments().value(1)=="--show"?app.arguments().value(2):QString{};
    if(!fixture.isEmpty() && (!QDir::isAbsolutePath(fixture) || QFileInfo::exists(fixture) || !QDir().mkpath(fixture))) return 19;
    const auto path=QDir::toNativeSeparators(fixture.isEmpty()?temp.filePath("The recording.wav"):fixture+"/Crown.wav");
    const auto speech=QString("Please remember to bring the camera and the microphone to the studio tomorrow morning.");
    bool ok=false;
    std::thread worker([&]{ok=temporaryRead(speech,path,0);});
    worker.join();
    if(!ok) return 3;
    rt::AudioSync sync;
    auto model=sync.transcriptionModelCombo();
    if(!model || model->currentData().toString()!="small" || model->findData("large-v3-turbo")<0) return 4;
    if(!sync.loadScript("CROWN: "+speech.toStdString()+(fixture.isEmpty()?"\nCHIME: This line still needs a recording.\n":"\nKILO: I will be there with the lights and the cables.\n"),
                        "memory://Speech") || !sync.importAudio(path.toStdString())) return 5;

    auto drawer=sync.findChild<QWidget*>("AudioSidePanel");
    if(!drawer) return 9;
    auto sidebar=new review::SourceSidebar(&sync,drawer->findChild<QStackedWidget*>());
    sync.layout()->addWidget(sidebar);
    auto list=sidebar->findChild<QListWidget*>("SharedRecordings");
    auto picker=sidebar->findChild<QComboBox*>("RecordingSpeaker");
    if(!list || !picker || list->count()!=1) return 10;
    list->setCurrentRow(0);
    int crown=picker->findText("CROWN",Qt::MatchFixedString);
    if(crown<=0 || picker->currentIndex()!=0) return 11;
    picker->setCurrentIndex(crown);
    picker->activated(crown);
    list->clearSelection();
    list->setCurrentRow(0,QItemSelectionModel::ClearAndSelect);
    if(picker->currentIndex()!=crown) return 12;
    QEventLoop event;
    int segments=-1;
    bool failed=false;
    QObject::connect(&sync,&rt::AudioSync::transcriptionFinished,&event,[&](int count){segments=count;event.quit();});
    QObject::connect(&sync,&rt::AudioSync::transcriptionFailed,&event,[&](QString error){
        failed=true;
        std::cerr<<error.toStdString()<<std::endl;
        event.quit();
    });
    QObject::connect(&sync,&rt::AudioSync::transcriptionProgress,&event,[&](float,QString status){
        if(status.contains("download",Qt::CaseInsensitive)) failed=true;
    });
    QTimer::singleShot(0,&sync,&rt::AudioSync::startTranscription);
    QTimer::singleShot(150000,&event,&QEventLoop::quit);
    event.exec();
    if(failed || segments<=0) return 6;
    // Exercise the text-only matching path on a copy with no word timings.
    const auto &session=sync.audioSessions()->current();
    auto clips=session.clips;
    const auto speakers=studio2::SpeakerChoices::assignments(session);
    if(speakers.size()!=1) return 15;
    std::vector<rt::TranscriptionResult> plain(session.audioPaths.size());
    rt::audiosync::SyncSource source{session.script.get(),session.audioPaths,plain,session.audioSamples};
    auto heuristic=rt::audiosync::matchWithSpeakers(source,clips,{},speakers);
    if(heuristic.matchCount!=1 || clips.empty() || clips.front().scriptLineNumber!=1) return 16;
    sync.runAutoSync();
    sync.finishCardBuild();
    bool matched=false;
    for(int i=0;i<sync.clipCount();++i) {
        const auto &clip=sync.clip(i);
        std::cout<<"Line "<<clip.scriptLineNumber<<" ["<<clip.start<<", "<<clip.end<<"] "<<clip.transcript<<std::endl;
        if(clip.sourceFile!=path.toStdString()) return 13;
        if(clip.scriptLineNumber==1 && clip.matchState>0 && clip.end>clip.start && clip.start>=0)
            matched=true;
        if(clip.scriptLineNumber==2 && clip.matchState>0) return 7;
    }
    if(!matched) return 8;
    if(!fixture.isEmpty()) return showtest::exercise(sync,fixture,path,speech);
    list->setCurrentRow(0,QItemSelectionModel::ClearAndSelect);
    picker->setCurrentIndex(0);
    picker->activated(0);
    if(!studio2::SpeakerChoices::assignments(sync.audioSessions()->current()).empty()) return 14;
    std::cout<<"Local speech to Whisper to partial script alignment passed."<<std::endl;
    return 0;
}
