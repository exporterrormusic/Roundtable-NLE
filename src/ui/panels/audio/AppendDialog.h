#pragma once
#include "Retake.h"
#include "panels/audio/AudioSync.h"
#include "ai/ScriptMatcher.h"
#include <QDialog>
#include <QDir>
#include <QDialogButtonBox>
#include <QLabel>
#include <QListWidget>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>
#include <QMessageBox>
#include <QScopeGuard>

namespace studio2 {
inline constexpr auto TimingRole = "roundtableTimingVoice";
inline constexpr auto TimingPlaced = "roundtableTimingVoicePlaced";
inline constexpr auto AppendRole = "roundtableAppendLines";
inline constexpr auto NewLinesRole = "roundtableAppendNewLinked";
inline constexpr auto AppendChoice = "Append selected lines to end of current sequence…";

inline constexpr auto RetakeChoice = "Replace selected linked takes in current sequence…";
inline constexpr auto RetakeRole = "roundtableReplaceLinked";

inline QVariantList chooseAppend(AudioSync &sync, Timeline &timeline,bool &replace,bool newOnly=false) {
    auto &session=sync.audioSessions()->current();
    const auto clips=audiosync::exportedClips(session.script.get(),session.clips);
    if (clips.empty()) {
        QMessageBox::information(&sync,"Append lines","Confirm at least one take first.");
        return {};
    }
    QDialog dialog(&sync);
    dialog.setWindowTitle((replace?"Replace takes in ":"Append to ")+QString::fromStdString(timeline.name()));
    if(newOnly) dialog.setWindowTitle("Add new lines to "+QString::fromStdString(timeline.name()));
    dialog.resize(replace?820:680,replace?570:490);
    auto form=new QVBoxLayout(&dialog);
    auto note=new QLabel("Checked lines will be placed in script order after the last clip. "
                         "These copies stay separate from later re-syncs.");
    if(replace) note->setText("Match by speaker and dialogue, even when line numbers change. Older clips use speaker and line number. Review the checked takes before replacing.");
    if(newOnly) note->setText("Only new confirmed lines are shown. Add them after the last clip with default shots and keep them linked for retakes. Existing edits stay in place.");
    note->setWordWrap(true);
    form->addWidget(note);
    auto filter=new QLineEdit;
    filter->setPlaceholderText(replace?"Find a line, speaker, clip label or recording":"Find a line or speaker");
    form->addWidget(filter);
    auto list=new QListWidget;
    list->setSelectionMode(QAbstractItemView::NoSelection);
    form->addWidget(list,1);
    const auto linked=linkedLines(timeline);
    const DialogueLinks links(timeline,session.script.get());
    std::map<int,std::vector<const AudioClip*>> old;
    if(replace) {
        for(size_t t=0;t<timeline.trackCount();++t)
            for(size_t i=0;i<timeline.track(t)->clipCount();++i) {
                auto c=timeline.track(t)->clip(i);
                if(c->syncLine()>=0 && c->clipType()==ClipType::Audio)
                    old[c->syncLine()].push_back(static_cast<const AudioClip*>(c));
            }
    }
    const auto plan=replace?audiosync::planExport(session.script.get(),clips):audiosync::ExportPlan{};
    std::map<int,std::vector<const audiosync::PlannedAudio*>> incoming;
    for(const auto &range:plan.audio) incoming[range.line].push_back(&range);
    auto seconds=[](int64_t tick){return QString::number(tick/48000.,'f',3);};
    auto describe=[&](const std::string &path,int64_t start,int64_t duration) {
        return QString("%1   %2–%3 s").arg(QFileInfo(QString::fromStdString(path)).fileName(),
            seconds(start),seconds(start+duration));
    };
    const auto additions=newOnly?newLineLinks(timeline,session.script.get(),clips):NewLineLinks{};
    std::map<int,QString> scriptText;
    if(newOnly && session.script) {
        for(const auto &line:session.script->lines) {
            if(!additions.contains(line.lineNumber)) continue;
            scriptText.emplace(line.lineNumber,QString("%1    %2    %3").arg(line.lineNumber).arg(
                QString::fromStdString(line.character),QString::fromStdString(line.dialogue).simplified()));
        }
    }
    std::set<int> seen;
    for(auto clip:clips) {
        int n=clip->scriptLineNumber;
        if (newOnly && !additions.contains(n)) continue;
        if (!seen.insert(n).second) continue;
        auto text=QString("%1    %2    %3").arg(n).arg(QString::fromStdString(clip->character),
            QString::fromStdString(clip->transcript).simplified());
        if(newOnly) text=scriptText.at(n);
        bool changed=false;
        QString details;
        if(replace) {
            const int target=links.target(n);
            const auto &matches=old[target<0?n:target];
            if(matches.empty()) continue;
            const auto &takes=incoming[n];
            if(target<0) {
                text="Check revised or repeated dialogue     "+text+"\nAppend instead for manual placement.";
            } else if(matches.size()==1 && takes.size()==1) {
                if(target!=n) text+=QString("    (was line %1)").arg(target);
                if(!links.tagged.contains(target)) text+="    (verify line number)";
                const auto before=matches.front();
                const auto after=takes.front();
                auto original=QString::fromStdString(before->mediaPath());
                auto replacement=QString::fromStdString(after->sourceFile);
                changed=QDir::cleanPath(original)!=QDir::cleanPath(replacement) ||
                        before->sourceIn()!=after->sourceIn || before->duration()!=after->duration;
                const auto current=describe(before->mediaPath(),before->sourceIn(),before->duration());
                const auto next=describe(after->sourceFile,after->sourceIn,after->duration);
                const auto label=QString::fromStdString(before->label()).simplified();
                text=(changed?QString("Changed"):QString("Same take"))+"     "+text+
                    "\nAt "+seconds(before->timelineIn())+" s     "+current+"     "+label+
                    "\nNew take     "+next;
                details="\n"+original+"\n"+replacement;
            } else {
                text="Review split or missing ranges     "+text+
                     "\nUse Append instead for manual placement.";
            }
        }
        auto row=new QListWidgetItem(text,list);
        row->setToolTip((text+details).toHtmlEscaped().replace("\n","<br>"));
        row->setData(Qt::UserRole+1,changed);
        row->setData(Qt::UserRole,n);
        row->setCheckState(!newOnly && (replace || linked.contains(links.target(n)))?Qt::Unchecked:Qt::Checked);
    }
    if(!list->count()) {
        if(newOnly) {
            QMessageBox::information(&sync,"Add new lines","No new linked lines are available. Use Append selected lines for manual placement.");
            return {};
        }
        QMessageBox::information(&sync,"Replace takes","No confirmed lines have matching audio in this sequence. Use Append selected lines for new recordings.");
        return {};
    }
    auto bar=new QDialogButtonBox(QDialogButtonBox::Cancel);
    auto all=bar->addButton("Check visible", QDialogButtonBox::ActionRole);
    auto changedOnly=replace?bar->addButton("Check changed",QDialogButtonBox::ActionRole):nullptr;
    if(changedOnly) changedOnly->setToolTip("Select only visible lines with a different source file or trim. Clears other checks.");
    auto none=bar->addButton("Clear all", QDialogButtonBox::ActionRole);
    auto go=bar->addButton("Append",QDialogButtonBox::AcceptRole);
    form->addWidget(bar);
    auto selection=[list] {
        QVariantList rows;
        for(int i=0;i<list->count();i++)
            if(list->item(i)->checkState()==Qt::Checked) rows << list->item(i)->data(Qt::UserRole);
        return rows;
    };
    auto refresh=[=] {
        const auto count=selection().size();
        go->setEnabled(count>0);
        go->setText(QString(replace?"Preview (%1)":newOnly?"Add linked (%1)":"Append (%1)").arg(count));
    };
    QObject::connect(filter,&QLineEdit::textChanged,list,[list](QString query){
        for(int i=0;i<list->count();i++)
            list->item(i)->setHidden(!list->item(i)->text().contains(query,Qt::CaseInsensitive));
    });
    QObject::connect(list,&QListWidget::itemChanged,&dialog,refresh);
    if(changedOnly) QObject::connect(changedOnly,&QPushButton::clicked,&dialog,[=]{
        QSignalBlocker blocker(list);
        for(int i=0;i<list->count();i++) {
            auto row=list->item(i);
            row->setCheckState(!row->isHidden() && row->data(Qt::UserRole+1).toBool()?Qt::Checked:Qt::Unchecked);
        }
        refresh();
    });
    for(auto b:{all,none})
        QObject::connect(b,&QPushButton::clicked,&dialog,[=]{
            QSignalBlocker blocker(list);
            for(int i=0;i<list->count();i++)
                if (b==none || !list->item(i)->isHidden())
                    list->item(i)->setCheckState(b==none?Qt::Unchecked:Qt::Checked);
            refresh();
        });
    QObject::connect(bar,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    QObject::connect(bar,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    refresh();
    if(dialog.exec()!=QDialog::Accepted) return {};
    const auto rows=selection();
    if(!replace || rows.isEmpty()) return rows;
    const auto &live=sync.audioSessions()->current();
    auto chosen=audiosync::exportedClips(live.script.get(),live.clips);
    std::erase_if(chosen,[&](const auto *c){return !rows.contains(QVariant(c->scriptLineNumber));});
    const auto report=retake(timeline,audiosync::planExport(live.script.get(),chosen),false,live.script.get());
    QMessageBox preview(&sync);
    preview.setWindowTitle("Review selected takes");
    auto cancel=preview.addButton(QMessageBox::Cancel);
    preview.setDefaultButton(cancel);
    QPushButton *update=nullptr;
    if(report && report.replaced==rows.size()) {
        preview.setText(QString("Replace %1 linked take(s) in %2?").arg(report.replaced)
                        .arg(QString::fromStdString(timeline.name())));
        preview.setInformativeText(QString("Duration change %1 s. %2 linked clip(s) move and %3 shot layer(s) resize. "
           "Other performances and custom shot choices stay in place relative to the dialogue. Undo reverses this batch.")
            .arg(report.delta/48000.,0,'f',3).arg(report.moved).arg(report.resized));
        update=preview.addButton("Replace takes",QMessageBox::AcceptRole);
    } else {
        preview.setText("These takes cannot safely replace the current edit.");
        preview.setInformativeText(report.conflict+" You can append them at the end for manual placement.");
    }
    auto append=preview.addButton("Append instead",QMessageBox::ActionRole);
    preview.exec();
    if(preview.clickedButton()==append) replace=false;
    else if(!update || preview.clickedButton()!=update) return {};
    return rows;
}

// Guard against removing back-linked edits when a recording pass is incomplete.
inline bool confirmSync(AudioSync &sync,const Timeline &timeline) {
    auto missing=linkedLines(timeline);
    if (missing.empty() && timeline.duration()==0) return true;
    QString detail;
    if (missing.empty()) {
        detail="This sequence already contains edits. A full sync can replace speaker tracks and shot groups. "
               "Use Append selected lines to keep the current cut intact.";
    } else {
        const auto &s=sync.audioSessions()->current();
        auto plan=audiosync::planExport(s.script.get(),audiosync::exportedClips(s.script.get(),s.clips));
        for (const auto &range:plan.audio) missing.erase(range.line);
        if(plan.audio.empty()) return true;
        QStringList revised;
        const DialogueLinks links(timeline,s.script.get());
        for(size_t t=0;t<timeline.trackCount();++t) {
            auto track=timeline.track(t);
            for(size_t i=0;i<track->clipCount();++i) {
                auto c=dynamic_cast<const AudioClip*>(track->clip(i));
                if(c && c->syncLine()>=0 && (links.target(c->syncLine())!=c->syncLine() ||
                   !review::voice::matchesLine(QString::fromStdString(c->mediaPath()),s.script.get(),c->syncLine())))
                    revised<<QString::number(c->syncLine());
            }
        }
        revised.removeDuplicates();
        if(!revised.isEmpty()) detail="Check linked dialogue on lines "+revised.join(", ")+
            ". Full sync uses line numbers and could replace the wrong dialogue. Cancel and use Replace selected linked takes for a retake. ";
        if(missing.empty() && revised.isEmpty()) return true;
        QStringList lines;
        for(int line:missing) lines<<QString::number(line);
        if(!missing.empty()) detail+="This pass has no confirmed audio for linked lines "+lines.join(", ")+
            ". Continuing will remove their linked clips. Cancel to keep the current cut and append selected takes instead.";
    }
    return QMessageBox::warning(&sync,"Review timeline changes",detail,
        QMessageBox::Cancel|QMessageBox::Apply,QMessageBox::Cancel)==QMessageBox::Apply;
}
}
