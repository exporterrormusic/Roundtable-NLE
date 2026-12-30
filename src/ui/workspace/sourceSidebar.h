#pragma once
#include "panels/audio/AudioSync.h"
#include "Settings.h"
#include <QtWidgets>
#include "panels/audio/SpeakerChoices.h"
namespace review
{
// The outer sidebar scrolls. A grip can grow this list even when the
// recording and transcription controls already occupy their minimum sizes.
class ScriptHeightGrip final : public QWidget
{
    static constexpr int row = 48;
    static constexpr int initial = 3 * row + 8;
    static constexpr auto key = "ScriptSync/SessionListHeight";
    QListWidget* list;
    int origin{}, startHeight{};

    void resizeList(int height)
    {
        list->setFixedHeight(qBound(row + 8, height, 32 * row + 8));
    }
    void save() const { rt::appSettings().setValue(key, list->height()); }

public:
    explicit ScriptHeightGrip(QListWidget* sessions) : list(sessions)
    {
        setObjectName("ScriptHeightGrip");
        setAccessibleName(tr("Resize script list"));
        setToolTip(tr("Drag to resize scripts. Double-click to reset."));
        setCursor(Qt::SizeVerCursor);
        setFocusPolicy(Qt::StrongFocus);
        setFixedHeight(14);
        resizeList(rt::appSettings().value(key, initial).toInt());
    }
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(0, 6, width(), 1, QColor("#383e47"));
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(underMouse() || hasFocus() ? "#91c4ff" : "#76879b"));
        p.drawRoundedRect(width()/2 - 23, 5, 46, 4, 2, 2);
    }
    void enterEvent(QEnterEvent*) override { update(); }
    void leaveEvent(QEvent*) override { update(); }
    void mousePressEvent(QMouseEvent* e) override
    {
        if (e->button() != Qt::LeftButton) return;
        origin = qRound(e->globalPosition().y());
        startHeight = list->height();
    }
    void mouseMoveEvent(QMouseEvent* e) override
    {
        if (e->buttons() & Qt::LeftButton)
            resizeList(startHeight + qRound(e->globalPosition().y()) - origin);
    }
    void mouseReleaseEvent(QMouseEvent* e) override
    {
        if (e->button() == Qt::LeftButton) save();
    }
    void mouseDoubleClickEvent(QMouseEvent* e) override
    {
        if (e->button() != Qt::LeftButton) return;
        resizeList(initial);
        save();
        mousePressEvent(e);
    }
    void keyPressEvent(QKeyEvent* e) override
    {
        if (e->key() == Qt::Key_Up) resizeList(list->height() - row);
        else if (e->key() == Qt::Key_Down) resizeList(list->height() + row);
        else return QWidget::keyPressEvent(e);
        save();
    }
};

// The existing controls retain the AudioSync session, import, playback and job handlers.
// There is only one visible list. Clear Selected still reads the transcription model's current item.
class SourceSidebar final : public QScrollArea
{
    rt::AudioSync *audio;
    QListWidget *files, *transcripts;
    QPushButton *clearOne, *remove;
    QTimer pending;
    QWidget *speakerRow;
    QComboBox *speaker;
    void showSpeaker(int index)
    {
        const auto &session=audio->audioSessions()->current();
        QSignalBlocker guard(speaker);
        speaker->clear();
        bool visible=index>=0 && session.script && !session.script->isShotScript() &&
                     !session.script->characters.empty();
        speakerRow->setVisible(visible);
        if(!visible) return;
        speaker->addItem("From filename",QString());
        for(const auto &name:session.script->characters) {
            auto label=QString::fromStdString(name);
            speaker->addItem(label,label);
        }
        const auto path=QString::fromStdString(session.audioPaths.at(index));
        const auto chosen=studio2::SpeakerChoices(session).get(path);
        speaker->setCurrentIndex(std::max(0,speaker->findData(chosen)));
        speaker->setProperty("recording",path);
        speaker->setProperty("session",qulonglong(session.identity));
    }
    static QPushButton *button(QWidget *page, QString suffix)
    {
        for (auto b : page->findChildren<QPushButton *>())
            if (b->text().endsWith(suffix, Qt::CaseInsensitive))
                return b;
        qFatal("Missing AudioSync control %s", qPrintable(suffix));
        return nullptr;
    }
    static QLabel *heading(QString text)
    {
        auto l = new QLabel(text);
        l->setStyleSheet("background:transparent;color:#e0e5ed;font:600 14px 'Segoe UI';border:none;");
        return l;
    }
    static QPushButton *command(QPushButton *b, QString text)
    {
        b->setText(text);
        b->setAccessibleName(text);
        b->setFixedHeight(28);
        b->setStyleSheet(
            R"(QPushButton{min-height:26px;max-height:26px;padding:0 9px;font:600 12px 'Segoe UI';background:#323843;color:#e0e5ed;border:1px solid #434955;border-radius:3px;}
        QPushButton:hover{background:#414c5b;}QPushButton:disabled{color:#858c96;background:#272b31;border-color:#353a44;})");
        return b;
    }
    void syncSelection()
    {
        auto selected = files->selectedItems();
        int index = -1;
        if (selected.size() == 1)
        {
            auto path = selected.first()->data(Qt::UserRole).toString().toStdString();
            const auto &paths = audio->audioPaths();
            auto it = std::find(paths.begin(), paths.end(), path);
            if (it != paths.end())
                index = int(it - paths.begin());
        }
        showSpeaker(index);
        transcripts->setCurrentRow(index);
        clearOne->setEnabled(index >= 0 && transcripts->isEnabled());
        remove->setEnabled(!selected.isEmpty() && files->isEnabled());
    }
    void refresh()
    {
        const auto &s = audio->audioSessions()->current();
        QSet<QString> done;
        for (auto &c : s.clips)
            done.insert(QString::fromStdString(c.sourceFile));
        for (size_t i = 0; i < s.allTranscriptionResults.size() && i < s.audioPaths.size(); ++i)
            if (!s.allTranscriptionResults[i].segments.empty())
                done.insert(QString::fromStdString(s.audioPaths[i]));
        for (int i = 0; i < files->count(); ++i)
        {
            auto item = files->item(i);
            auto row = files->itemWidget(item);
            if (!row)
                continue;
            auto path = item->data(Qt::UserRole).toString();
            auto badge = row->findChild<QLabel *>("SourceState");
            if (!badge)
            {
                auto top = qobject_cast<QHBoxLayout *>(row->layout()->itemAt(0)->layout());
                if (!top)
                    continue;
                badge = new QLabel;
                badge->setObjectName("SourceState");
                top->addWidget(badge);
            }
            bool complete = done.contains(path);
            badge->setText(complete ? "Transcribed" : "Pending");
            badge->setStyleSheet(QString("font:600 11px 'Segoe UI';color:%1;border:0;background:transparent;")
                                     .arg(complete ? "#83d3b7" : "#eac78b"));
            item->setSizeHint(QSize(0, std::max(112, row->sizeHint().height() + 8)));
        }
        syncSelection();
    }

  public:
    SourceSidebar(rt::AudioSync *a, QStackedWidget *stack) : audio(a)
    {
        setObjectName("SourceSidebar");
        setWidgetResizable(true);
        setFrameShape(QFrame::NoFrame);
        setMinimumWidth(280);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        auto page = new QWidget;
        page->setObjectName("SourceControls");
        page->setStyleSheet("#SourceControls{background:#202329;}");
        auto body = new QVBoxLayout(page);
        body->setContentsMargins(12, 12, 12, 12);
        body->setSpacing(9);
        auto script = stack->widget(0), media = stack->widget(1), tx = stack->widget(2);
        // Find status fields before changing layout indices.
        auto scriptStatus = qobject_cast<QLabel *>(script->layout()->itemAt(4)->widget());
        auto mediaStatus = qobject_cast<QLabel *>(media->layout()->itemAt(2)->widget());
        auto progress = tx->findChild<QProgressBar *>();
        auto txStatus = qobject_cast<QLabel *>(tx->layout()->itemAt(tx->layout()->indexOf(progress) + 1)->widget());
        auto format = script->layout()->itemAt(script->layout()->count() - 2)->widget();
        auto sessions = script->findChild<QListWidget *>();
        files = media->findChild<QListWidget *>();
        transcripts = tx->findChild<QListWidget *>();
        sessions->setObjectName("ScriptSessions");
        files->setObjectName("SharedRecordings");
        auto load = button(script, "Load Script"), importButton = button(media, "Import Media Files..."),
             sortButton = button(media, "Remove Selected");
        auto model = tx->findChild<QComboBox *>(), sort = media->findChild<QComboBox *>();
        auto cancel = tx->findChild<QPushButton *>("cancelTranscriptionButton");
        clearOne = button(tx, "Clear Selected");
        auto clearAll = button(tx, "Clear All");
        auto run = a->transcribeButton();
        auto line = [body] {
            auto r = new QFrame;
            r->setFixedHeight(1);
            r->setStyleSheet("background:#383e47;border:0;");
            body->addWidget(r);
        };
        auto row = [body] {
            auto r = new QHBoxLayout;
            r->setSpacing(6);
            body->addLayout(r);
            return r;
        };
        auto scriptHeader = row();
        scriptHeader->addWidget(heading("Scripts"));
        scriptHeader->addStretch();
        auto help = new QPushButton("?");
        help->setToolTip("Script format");
        help->setAccessibleName("Script format");
        scriptHeader->addWidget(command(help, "?"));
        scriptHeader->addWidget(command(load, "Load script…"));
        load->setToolTip("Load a Google Docs URL, script file or pasted text");
        auto hint = format->findChild<QLabel *>()->text();
        connect(help, &QPushButton::clicked, this,
                [help, hint] { QWhatsThis::showText(help->mapToGlobal(help->rect().bottomLeft()), hint, help); });
        auto* heightGrip = new ScriptHeightGrip(sessions);
        sessions->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        sessions->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        sessions->setToolTip("Choose a script. Right-click to rename, refresh or remove it.");
        body->addWidget(sessions);
        body->addWidget(heightGrip);
        body->addWidget(scriptStatus);
        auto mediaHeader = row();
        mediaHeader->addWidget(heading("Recordings"));
        mediaHeader->addStretch();
        mediaHeader->addWidget(command(importButton, "Import media…"));
        auto meta = row();
        meta->addWidget(mediaStatus, 1);
        meta->addWidget(new QLabel("Sort"));
        meta->addWidget(sort);
        sort->setFixedWidth(90);
        files->setMinimumHeight(150);
        files->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        files->setStyleSheet(
            "QListWidget{background:#191c21;border:1px solid #353b44;outline:none;}QListWidget::item{border-bottom:1px "
            "solid #393e46;padding:2px 5px;}QListWidget::item:selected{background:#30435b;}");
        body->addWidget(files, 1);
        if (auto* framing = a->findChild<QPushButton*>("videoFraming")) {
            const bool available = !framing->isHidden();
            body->addWidget(framing);
            framing->setMinimumHeight(32);
            framing->setVisible(available);
        }
        speakerRow = new QWidget;
        auto speakerLayout = new QHBoxLayout(speakerRow);
        speakerLayout->setContentsMargins(0,0,0,0);
        speakerLayout->addWidget(new QLabel("Speaker"));
        speaker = new QComboBox;
        speaker->setObjectName("RecordingSpeaker");
        speaker->setAccessibleName("Speaker for Auto-Sync");
        speaker->setToolTip("Choose a character for this recording, then run Auto-Sync. Confirmed takes stay in place.");
        speaker->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        speaker->setMinimumContentsLength(8);
        speakerLayout->addWidget(speaker,1);
        body->addWidget(speakerRow);
        connect(speaker,&QComboBox::activated,this,[this](int index) {
            auto selected=files->selectedItems();
            const auto &session=audio->audioSessions()->current();
            auto path=speaker->property("recording").toString();
            if(index<0 || selected.size()!=1 || session.identity!=speaker->property("session").toULongLong() ||
               selected.front()->data(Qt::UserRole).toString()!=path) {
                syncSelection();
                return;
            }
            studio2::SpeakerChoices(session).set(path,speaker->itemData(index).toString());
        });
        auto actions = row();
        remove = command(sortButton, "Remove");
        remove->setToolTip("Remove selected recordings from sync");
        actions->addWidget(remove);
        actions->addStretch();
        actions->addWidget(command(clearOne, "Clear transcript"));
        clearOne->setToolTip("Clear the transcript for one selected recording");
        auto more = new QPushButton;
        actions->addWidget(command(more, "…"));
        more->setToolTip("Transcript actions");
        auto menu = new QMenu(more);
        auto reset = menu->addAction("Clear all transcripts…", clearAll, &QPushButton::click);
        connect(menu, &QMenu::aboutToShow, this, [=] { reset->setEnabled(clearAll->isEnabled()); });
        more->setMenu(menu);
        line();
        body->addWidget(heading("Transcription"));
        model->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        model->setMinimumContentsLength(10);
        model->setToolTip("Speech recognition model");
        body->addWidget(model);
        auto jobs = row();
        jobs->addWidget(command(run, "Transcribe all"), 1);
        jobs->addWidget(command(cancel, "Cancel"));
        run->setObjectName("RunTranscription");
        run->setStyleSheet(run->styleSheet() + " QPushButton:enabled{color:#ddebff;background:#314c6e;border-color:#"
                                               "50739e;} QPushButton:enabled:hover{background:#405e84;}");
        body->addWidget(progress);
        body->addWidget(txStatus);
        for (auto label : {scriptStatus, mediaStatus, txStatus})
            label->setStyleSheet("background:transparent;color:#b4bec9;font:12px 'Segoe UI';border:none;");
        for (auto combo : {sort, model, speaker})
        {
            combo->setFixedHeight(28);
            combo->setStyleSheet("QComboBox{color:#dce3ee;font:12px 'Segoe UI';padding:3px "
                                 "6px;background:#181b20;border:1px solid #414752;border-radius:2px;}");
        }
        setWidget(page);
        pending.setSingleShot(true);
        pending.setInterval(0);
        connect(&pending, &QTimer::timeout, this, [this] { refresh(); });
        // QScrollArea deletes the child lists after the sidebar's member
        // timer is destroyed. Their models can emit modelReset while dying.
        // Bind every refresh request to the lifetime of the timer itself.
        auto update = [this] { pending.start(); };
        connect(files->model(), &QAbstractItemModel::rowsInserted, &pending, update);
        connect(files, &QListWidget::itemSelectionChanged, &pending, [this] { syncSelection(); });
        connect(transcripts->model(), &QAbstractItemModel::rowsInserted, &pending, update);
        connect(files->model(), &QAbstractItemModel::modelReset, &pending, update);
        connect(a, &rt::AudioSync::transcriptionFinished, &pending, update);
        connect(a, &rt::AudioSync::transcriptionFailed, &pending, update);
        connect(a, &rt::AudioSync::voiceContextChanged, &pending, update);
        refresh();
    }
};
} // namespace review
