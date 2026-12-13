#pragma once
#include "Collect.h"
#include "MainWindow.h"
#include "panels/project/ProjectPanel.h"
namespace studio2 {
inline void collectProject(rt::MainWindow &window) {
    auto saved=QFileDialog::getOpenFileName(&window,"Collect a saved project",{},"Roundtable projects (*.rtp)");
    if(saved.isEmpty()) return;
    Collection plan;
    CollectProgress state;
    const auto root=rt::findProjectRoot();
    auto run=[&](const QString &title,auto task)->bool {
        QProgressDialog progress(title,"Cancel",0,0,&window);
        progress.setWindowTitle("Collect Project and Media");
        progress.setMinimumWidth(440);
        progress.setWindowModality(Qt::ApplicationModal);
        progress.setMinimumDuration(0);
        progress.setAutoClose(false);
        progress.setAutoReset(false);
        if(plan.bytes) progress.setMaximum(1000);
        QObject::connect(&progress,&QProgressDialog::canceled,&progress,[&]{state.cancel=true;});
        auto worker=std::async(std::launch::async,task);
        QTimer update;
        QObject::connect(&update,&QTimer::timeout,&progress,[&]{
            if(worker.wait_for(std::chrono::seconds(0))==std::future_status::ready) {
                progress.accept();
                return;
            }
            if(progress.maximum()>0) progress.setValue(int(1000.0*state.written.load()/plan.bytes));
        });
        update.start(140);
        if(progress.exec()!=QDialog::Accepted) state.cancel=true;
        bool ok=worker.get();
        if(!ok && !state.cancel) QMessageBox::warning(&window,"Collect Project and Media",plan.error);
        return ok;
    };
    try {
        if(!run("Checking the saved project and its media…",[&]{return plan.prepare(root,saved,state);})) return;
        QMessageBox info(&window);
        info.setWindowTitle("Collect Project and Media");
        info.setTextFormat(Qt::PlainText);
        info.setText(QString("Copy %1 files (%2) into %3?").arg(plan.parts.size())
            .arg(QLocale().formattedDataSize(plan.bytes),plan.relative));
        auto desc=QString("Only the saved version is collected. Existing files stay in place. Keep this folder under projects when moving it to another Roundtable installation. Shared character libraries, plug-ins and fonts are separate.");
        if(!plan.missing.empty()) {
            info.setIcon(QMessageBox::Warning);
            desc+="\n\n"+QString("%1 unresolved references will keep their original paths. See details for the list.").arg(plan.missing.size());
        }
        info.setInformativeText(desc);
        auto details=plan.missing;
        if(!details.isEmpty()) details.prepend("Unresolved");
        details<<"Files to copy";
        for(auto &part:plan.parts) details<<part.source;
        info.setDetailedText(details.join("\n"));
        auto copy=info.addButton("Collect copy",QMessageBox::AcceptRole);
        auto cancel=info.addButton(QMessageBox::Cancel);
        info.setDefaultButton(plan.missing.empty()?copy:cancel);
        info.exec();
        if(info.clickedButton()!=copy) return;
        QString result;
        if(!run("Copying and verifying media…",[&]{result=plan.publish(state);return !result.isEmpty();})) return;
        if(QMessageBox::question(&window,"Project collected",QString("Saved %1. Open the collected copy?").arg(result),
            QMessageBox::Yes|QMessageBox::No,QMessageBox::No)==QMessageBox::Yes)
            window.projectPanel()->openProject(plan.name,result);
    } catch(const std::exception &ex) {
        QMessageBox::warning(&window,"Project collection failed",QString::fromUtf8(ex.what()));
    }
}
}
