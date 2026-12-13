// Roundtable 2 intentionally changes six assumptions in the original editor tests.
#include <QtWidgets>
#include <QTest>
#include "MainWindow.h"
#include "Theme.h"
#include "Settings.h"
#include "AppPaths.h"
#include "panels/audio/AudioSync.h"
#include "panels/characters/CharacterShotPanel.h"
#include "panels/characters/ShotComposer.h"
#include <iostream>
using namespace rt;
#define CHECK(expr) do { if(!(expr)) { std::cerr<<"Failed at "<<__LINE__<<": "<<#expr<<std::endl; return 1; } } while(false)

static QAction* workspace(MainWindow &window,QString name) {
    for(auto item:window.menuBar()->actions()) {
        auto menu=item->menu();
        if(!menu || menu->title().remove('&')!="Window") continue;
        QMetaObject::invokeMethod(menu,"aboutToShow",Qt::DirectConnection);
        for(auto entry:menu->actions())
            if(entry->menu() && entry->menu()->title()=="Workspaces")
                for(auto action:entry->menu()->actions())
                    if(action->text()==name) return action;
    }
    return nullptr;
}

int main(int argc,char **argv) {
    QApplication app(argc,argv);
    QTemporaryDir temporary;
    CHECK(temporary.isValid());
    const auto here=QDir::currentPath();
    CHECK(QDir::setCurrent(temporary.path()));
    const auto restore=qScopeGuard([&]{QDir::setCurrent(here);});
    QSettings::setDefaultFormat(QSettings::IniFormat);
    for(auto scope:{QSettings::UserScope,QSettings::SystemScope})
        QSettings::setPath(QSettings::IniFormat,scope,temporary.path());
    app.setApplicationName("PortableContracts");
    app.setOrganizationName("RoundtableTests");
    QSettings speech;
    CHECK(speech.fileName().startsWith(temporary.path()));
    auto ini=appSettings();
    CHECK(ini.fileName().startsWith(temporary.path()));
    ini.setValue("ProjectsDirectory",temporary.path());
    const auto root=std::filesystem::path(app.applicationDirPath().toStdWString());
    CHECK(AppPaths::root()==root);
    CHECK(AppPaths::assets()==root/"assets");
    CHECK(AppPaths::ffmpegExecutable()==root/"ffmpeg.exe");
    CHECK(std::filesystem::exists(root/"models/ggml-small.bin"));
    auto relocated=[](std::string path) {
        return std::filesystem::path(QString::fromStdString(AppPaths::relocatedToolPath(std::string(STUDIO_SOURCE)+"/"+path)).toStdWString());
    };
    CHECK(relocated("ffmpeg.exe")==root/"ffmpeg.exe");
    CHECK(relocated("missing/worker.exe")==root/"missing/worker.exe");
    CHECK(AppPaths::relocatedToolPath("custom/worker.exe")=="custom/worker.exe");
    std::cout<<"Portable paths passed"<<std::endl;
    Theme::apply();
    int prompts=0;
    QTimer guard;
    QObject::connect(&guard,&QTimer::timeout,[&]{
        if(auto box=qobject_cast<QMessageBox*>(app.activeModalWidget())) {
            ++prompts;
            box->reject();
        }
    });
    guard.start(15);
    {
        AudioSync sync;
        auto combo=sync.transcriptionModelCombo();
        CHECK(combo && prompts==0 && combo->currentData().toString()=="small");
        auto index=combo->findData("crisperwhisper-2-large-personal");
        CHECK(index>=0);
        combo->setCurrentIndex(index);
        CHECK(prompts==1 && combo->currentData().toString()=="small");
        speech.sync();
        CHECK(speech.value("transcription/crisperWhisperPersonalConsent").toString()=="declined");
        CHECK(!speech.value("transcription/crisperWhisperPersonalAccepted").toBool());
    }
    {
        AudioSync reopened;
        CHECK(prompts==1 && reopened.transcriptionModelCombo()->currentData().toString()=="small");
    }
    guard.stop();
    std::cout<<"Local speech fallback passed"<<std::endl;
    for(bool collapsed:{false,true}) {
        ini.setValue("workspace/last_session/navCollapsed",collapsed);
        MainWindow window;
        window.setAttribute(Qt::WA_DontShowOnScreen);
        window.buildPanels();
        window.buildMenuBar();
        window.resize(1600,900);
        window.applyDefaultLayout();
        window.setCurrentPage(Page::Timeline);
        window.show();
        QTest::qWait(100);
        auto rail=window.findChild<QWidget*>("CompactNavRail");
        auto full=window.findChild<QWidget*>("MainNavRail");
        auto source=window.dockForPanel("Source Monitor");
        auto program=window.dockForPanel("Program Monitor");
        CHECK(rail && full && source && program);
        window.saveWorkspace("last_session");
        const auto initial=ini.value("workspace/last_session/dockState").toByteArray();
        CHECK(!initial.isEmpty());
        const auto key="WorkspacePresets/USE_AS_DEFAULT/dockState";
        ini.setValue(key,initial);
        for(QString name:{"Dual Monitors","Dual Monitors","Dual Monitors","Assembly","Editing"}) {
            auto action=workspace(window,name);
            CHECK(action && action->isEnabled());
            const bool wasDual=window.dualMonitorWorkspaceActive();
            action->trigger();
            QTest::qWait(120);
            CHECK(window.dualMonitorWorkspaceActive()==(name=="Dual Monitors" && !wasDual));
            CHECK(rail->isVisible() && rail->width()==48 && !full->isVisible());
            CHECK(window.dockForPanel("Source Monitor")==source);
            CHECK(window.dockForPanel("Program Monitor")==program);
            CHECK(ini.value(key).toByteArray()==initial);
        }
        if(!collapsed) {
            auto composer=window.shotComposer();
            CHECK(composer && composer->characterLibrary()->property("studioPendingLibrary").toBool());
            auto tabs=composer->libraryTabs();
            auto shots=composer->shotList()->count();
            window.setCurrentPage(Page::Characters);
            window.characterShotPanel()->setMode(CharacterShotPanel::Compose);
            QTest::qWait(350);
            for(auto list:{composer->characterLibrary(),composer->puppetLibrary(),
                           composer->backgroundLibrary(),composer->videoLibrary()}) {
                for(int i=0;i<tabs->count();++i)
                    if(tabs->widget(i)->isAncestorOf(list)) tabs->setCurrentIndex(i);
                QTest::qWait(60);
                CHECK(list->isVisible());
                CHECK(list->property("studioPendingLibrary").isValid());
                CHECK(!list->property("studioPendingLibrary").toBool());
                CHECK(composer->shotList()->count()==shots);
            }
            auto video=composer->videoLibrary();
            int resets=0;
            QObject::connect(video->model(),&QAbstractItemModel::modelReset,&window,[&]{ ++resets; });
            window.setCurrentPage(Page::Timeline);
            window.setCurrentPage(Page::Characters);
            QTest::qWait(80);
            CHECK(resets==0);
            QObject::disconnect(video->model(),nullptr,&window,nullptr);
        }
    }
    std::cout<<"Compact navigation and workspace persistence passed"<<std::endl;
    return 0;
}
