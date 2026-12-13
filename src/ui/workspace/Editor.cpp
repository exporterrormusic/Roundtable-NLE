#include "QtHelpers.h"
#include "Editor.h"
#include "LayoutMenu.h"
#include "panels/audio/AppendDialog.h"
#include "WorkingCopy.h"
#include "CheckEpisode.h"
#include "CollectDialog.h"
#include "MainWindow.h"
#include "panels/audio/AudioSync.h"
#include "panels/characters/CharacterShotPanel.h"
#include "panels/characters/ShotComposer.h"
#include "panels/project/ProjectBin.h"
#include "ai/Transcriber.h"
#include "spine/ModelManager.h"
#include "spine/ShotPreset.h"
#include "workspace.h"
#include <spdlog/spdlog.h>
using namespace rt;

namespace studio2 {
namespace {
// Preserve the original page actions and shortcuts. Shot Composer has its
// own rail button but shares the character page's underlying model.
void installPageMenu(MainWindow &mw,QWidget *nav,QToolButton *composer)
{
    if(!composer) return;
    auto group=nav->findChild<QButtonGroup*>();
    if(!group) return;
    QMenu *pages=nullptr;
    for(auto top:mw.menuBar()->actions()) {
        if(!top->menu() || top->text().remove('&')!="View") continue;
        for(auto item:top->menu()->actions())
            if(item->menu() && item->text().remove('&')=="Pages") pages=item->menu();
    }
    if(!pages) return;
    QAction *audio=nullptr;
    const QMap<QString,Page> modes={{"Projects",Page::Projects},{"Characters",Page::Characters},
        {"Audio",Page::Audio},{"Timeline",Page::Timeline},{"ComfyUI",Page::ComfyUI},{"Export",Page::Export}};
    for(auto action:pages->actions()) {
        auto match=modes.constFind(action->text().remove('&'));
        if(match==modes.cend()) continue;
        auto button=group->button(int(match.value()));
        if(!button) continue;
        if(match.value()==Page::Audio) {
            action->setText("Script Sync");
            button->setAccessibleName("Script Sync");
            audio=action;
        }
        action->setCheckable(true);
        QObject::connect(pages,&QMenu::aboutToShow,button,[button,action]{
            action->setChecked(button->isChecked());
        });
    }
    if(!audio) return;
    auto shots=new QAction("Shot Composer",pages);
    shots->setObjectName("OpenShotComposer");
    shots->setCheckable(true);
    QObject::connect(shots,&QAction::triggered,composer,&QToolButton::click);
    QObject::connect(pages,&QMenu::aboutToShow,composer,[composer,shots]{
        shots->setChecked(composer->isChecked());
    });
    pages->insertAction(audio,shots);
}

void polish(MainWindow &mw)
{
    review::studio(mw);
    for (auto b : mw.audioSync()->findChildren<QPushButton *>())
    {
        if (!b->text().contains("Auto-Sync"))
            continue;
        auto host = b->parentWidget();
        if (!host || !host->layout())
            continue;
        host->layout()->setSpacing(5);
        host->layout()->setContentsMargins(5, 0, 5, 0);
        for (auto x : host->findChildren<QPushButton *>(QString(), Qt::FindDirectChildrenOnly))
        {
            const QStringList actions = {"Auto-Sync",  "Confirm All", "Unconfirm All", "Clear Matches",
                                         "Close Gaps", "Re-export",   "Export"};
            for (auto name : actions)
                if (x->text().contains(name))
                {
                    x->setText(name == "Export" ? "Sync to Timeline" : name == "Re-export" ? "Re-sync" : name);
                    break;
                }
            x->setStyleSheet(x->styleSheet().replace("6px 16px", "5px 7px").replace("13px", "12px"));
        }
        break;
    }
}

}

void installOriginalLayouts(QSettings &settings) {
    if(settings.value("Studio/LayoutsInstalled",false).toBool()) return;
    auto source=layouts::library(layouts::libraryPath());
    if(!source.isEmpty() && !layouts::seed(settings,source))
        spdlog::warn("Could not seed original layouts. Current settings retained.");
}

bool mount(MainWindow &mw, const QString &temporaryDirectory, bool check)
{
    auto nav = mw.findChild<QWidget *>("CompactNavRail");
    if (!nav || !mw.audioSync() || !mw.shotComposer() || !mw.projectPanel()) return false;
    polish(mw);
    if(!layouts::install(mw)) spdlog::warn("Window menu unavailable");
    for (auto mainAction : mw.menuBar()->actions()) {
        auto menu=mainAction->menu();
        if (!menu) continue;
        for (auto open : menu->actions()) {
            if (open->shortcut()!=QKeySequence(QKeySequence::Open)) continue;
            auto copy=new QAction("Open Working Copy…",menu);
            copy->setObjectName("OpenWorkingCopy");
            copy->setStatusTip("Copy the project into Roundtable and open the copy. Source media stays linked.");
            auto actions=menu->actions();
            menu->insertAction(actions.value(actions.indexOf(open)+1),copy);
            auto collect=new QAction("Collect Project and Media…",menu);
            collect->setObjectName("CollectProjectMedia");
            collect->setStatusTip("Copy a saved project and its linked media into this installation.");
            menu->insertAction(actions.value(actions.indexOf(open)+1),collect);
            QObject::connect(collect,&QAction::triggered,&mw,[&mw]{collectProject(mw);});
            QObject::connect(copy,&QAction::triggered,&mw,[&mw]{
                auto source=QFileDialog::getOpenFileName(&mw,"Open Working Copy",{},
                    "Roundtable projects (*.rtp)");
                if(source.isEmpty()) return;
                QString error;
                auto path=makeWorkingCopy(source,QDir(rt::appSettings().value("ProjectsDirectory",rt::findProjectRoot()+"/projects").toString()),error);
                if (path.isEmpty()) {
                    QMessageBox::warning(&mw,"Working copy",error);
                    return;
                }
                mw.projectPanel()->openProject(QFileInfo(path).completeBaseName(),path);
            });
            break;
        }
    }
    auto composer = review::separateComposer(mw,nav);
    installPageMenu(mw,nav,composer);
    new review::ProjectStyle(mw);
    auto draft = review::scriptTools(mw, temporaryDirectory);
    if(draft) {
        draft->projectPath=[&mw]()->QString {
            auto p=mw.currentProject();
            return p?QString::fromStdWString(p->filePath().wstring()):QString{};
        };
        draft->append=[&mw](const ScriptLine &line,const QString &file,double seconds) {
            auto sync=mw.audioSync();
            if(!sync || !mw.currentProject() || !mw.timeline() ||
               linkedLines(*mw.timeline()).contains(line.lineNumber)) return false;
            QVariantMap request{{"line",line.lineNumber},{"text",QString::fromStdString(line.dialogue)},
                                {"seconds",seconds},{"file",file}};
            sync->setProperty(TimingPlaced,false);
            sync->setProperty(TimingRole,request);
            const auto reset=qScopeGuard([&]{sync->setProperty(TimingRole,{});sync->setProperty(TimingPlaced,{});});
            emit sync->exportRequested();
            return sync->property(TimingPlaced).toBool();
        };
    }
    if (!check) return true;
    auto group = nav->findChild<QButtonGroup *>();
    auto sources = mw.audioSync()->findChild<QWidget *>("SourceSidebar");
    if (!group || !sources || !draft || !composer) return false;
    auto menuShot=mw.findChild<QAction*>("OpenShotComposer");
    if(!menuShot || !mw.findChild<QAction*>("CollectProjectMedia")) return false;
    menuShot->trigger();
    if (!composer->isChecked() || mw.shotComposer()->isHidden()) return false;
    group->button(int(Page::Characters))->click();
    if(composer->isChecked() || !mw.shotComposer()->isHidden()) return false;
    composer->click();
    if (!composer->isChecked() || mw.shotComposer()->isHidden()) return false;
    group->button(int(Page::Audio))->click();
    if (mw.currentPage()!=Page::Audio || sources->isHidden()) return false;
    group->button(int(Page::Timeline))->click();
    group->button(int(Page::Projects))->click();
    if (QCoreApplication::arguments().contains("--check-layouts") && !layouts::verify(mw)) return false;
    group->button(int(Page::Projects))->click();
    if (!mw.findChild<QAction*>("OpenWorkingCopy") || !checkEpisode(mw,temporaryDirectory)) return false;
    spdlog::info("Roundtable 2 workspace check passed");
    return mw.currentPage()==Page::Projects;
}
}
