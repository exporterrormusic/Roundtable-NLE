#pragma once
#include "lines.h"
#include "sourceSidebar.h"
#include "Settings.h"
namespace review
{
// Preserve the editor's buttons and signal connections, including their shortcut targets.
struct Toolbar
{
    QWidget *content;
    QWidget *header;
    QHBoxLayout *bar;
    QList<QPushButton *> buttons;
    Toolbar(QWidget *area, QString id, QString title, QStringList names)
    {
        auto rail = area->findChild<QWidget *>(id);
        auto layout = static_cast<QBoxLayout *>(area->layout());
        auto native = content = new QWidget;
        auto panels = new QHBoxLayout(native);
        panels->setContentsMargins(0, 0, 0, 0);
        panels->setSpacing(0);
        layout->removeWidget(rail);
        rail->hide();
        while (layout->count())
        {
            auto item = layout->takeAt(0);
            auto w = item->widget();
            delete item;
            if (w)
                panels->addWidget(w);
        }
        panels->setStretch(panels->count() - 1, 1);
        layout->setDirection(QBoxLayout::TopToBottom);
        header = new QWidget;
        header->setObjectName("ModeHeader");
        header->setFixedHeight(47);
        header->setStyleSheet(R"(#ModeHeader{background:#191c21;border-bottom:1px solid #0f1116;}
        #ModeHeader QPushButton{border:0;border-bottom:2px solid transparent;background:transparent;font:600 13px 'Segoe UI';padding:0 16px;color:#a8b0bc;}
        #ModeHeader QPushButton:hover{background:#2b3039;color:#fff;}
        #ModeHeader QPushButton:checked{background:#242b35;color:#c3dfff;border-bottom:2px solid #79b9ff;})");
        bar = new QHBoxLayout(header);
        bar->setContentsMargins(18, 0, 12, 0);
        bar->setSpacing(0);
        auto heading = new QLabel(title);
        heading->setStyleSheet("color:#eff2f7;font:600 15px 'Segoe UI';padding-right:24px;background:transparent;");
        bar->addWidget(heading);
        buttons = rail->findChildren<QPushButton *>(QString(), Qt::FindDirectChildrenOnly);
        Q_ASSERT(names.size() == buttons.size());
        for (int i = 0; i < buttons.size(); ++i)
        {
            auto b = buttons[i];
            b->setStyleSheet("");
            b->setText(names.at(i));
            b->setAccessibleName(b->text());
            b->setMinimumWidth(0);
            b->setMaximumWidth(QWIDGETSIZE_MAX);
            b->setFixedHeight(46);
            b->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
            bar->addWidget(b);
            b->show();
        }
        bar->addStretch();
        layout->addWidget(header);
        layout->addWidget(content, 1);
    }
};
class ShotRow : public QStyledItemDelegate
{
  public:
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override
    {
        return {232, 82};
    }
    void paint(QPainter *p, const QStyleOptionViewItem &o, const QModelIndex &i) const override
    {
        p->save();
        auto r = o.rect;
        bool sel = o.state & QStyle::State_Selected;
        p->fillRect(r, QColor(sel ? "#344c69" : o.state & QStyle::State_MouseOver ? "#303641" : "#23262d"));
        if (sel)
            p->fillRect(r.left(), r.top(), 3, r.height(), QColor("#89c3ff"));
        auto icon = i.data(Qt::DecorationRole).value<QIcon>();
        icon.paint(p, r.left() + 10, r.top() + 14, 94, 53, Qt::AlignCenter);
        auto font = o.font;
        font.setFamily("Segoe UI");
        font.setPixelSize(13);
        font.setBold(true);
        p->setFont(font);
        auto line = r.adjusted(114, 9, -5, -51);
        auto text = [&](QString s, QString color) {
            p->setPen(QColor(color));
            p->drawText(line, Qt::AlignLeft | Qt::AlignVCenter,
                        p->fontMetrics().elidedText(s, Qt::ElideRight, line.width()));
            line.translate(0, 20);
        };
        auto parts = i.data().toString().split("   ·   ");
        text(parts.first(), "#edf0f6");
        font.setBold(false);
        font.setPixelSize(11);
        p->setFont(font);
        text(parts.size() > 1 ? parts.last() : i.data(Qt::UserRole + 1).toStringList().join(", "), "#abb6c4");
        auto layers = QString("%1 layers").arg(i.data(Qt::UserRole + 2).toInt());
        const bool def = i.data(Qt::UserRole + 3).toBool();
        text(def ? layers + "    •    Default" : layers, def ? "#f1bf74" : "#a4b0c0");
        p->restore();
    }
};
void studio(MainWindow &mw)
{
    auto area = mw.characterShotPanel();
    auto c = mw.shotComposer();
    Toolbar modes(area, "CharShotRail", "Characters",
                  {"Library", "Custom characters", "Convert", "Shot Composer", "Settings"});
    modes.buttons[3]->hide();
    modes.buttons[3]->setObjectName("ComposerAction");
    modes.buttons[0]->setObjectName("LibraryAction");
    auto work = area->findChild<QSplitter *>("ComposeWorkspaceSplitter");
    // CharacterShotPanel owns the horizontal Shows, Characters and Shots
    // columns and restores their individual widths when opening the composer.
    auto list = c->shotList();
    list->setItemDelegate(new ShotRow(list));
    list->setSpacing(1);
    list->setMouseTracking(true);
    auto main = c->findChild<QSplitter *>("ComposeMainSplitter");
    auto right = c->findChild<QSplitter *>("ComposeRightSplitter");
    auto left = c->findChild<QSplitter *>("ComposeLeftSplitter");
    auto arrange = [=](int id) {
        bool composing = id == 3;
        modes.header->setVisible(!composing);
        if (!composing)
            return;
        if (auto letters = area->findChild<QWidget *>("LetterSidePanel"))
            letters->hide();
        if (!work->property("sized").toBool())
        {
            main->setSizes({610, 478});
            if (left)
                left->setSizes({482, 309});
            if (right)
                right->setSizes({476, 300});
            work->setProperty("sized", true);
        }
    };
    QObject::connect(modes.buttons[3]->group(), &QButtonGroup::idClicked, area, arrange);
    for (auto box : {c->showFilterColumn(), c->charFilterColumn(), c->shotsColumn(), static_cast<QWidget *>(c)})
    {
        for (auto l : box->findChildren<QLabel *>())
        {
            auto name = l->text().trimmed();
            if (name.contains("COMPOSE"))
                name = "Preview";
            else if (name.endsWith("SHOTS"))
                name = "Shot presets";
            else if (name == "SHOWS")
                name = "Shows";
            else if (name == "CHARACTERS")
                name = "Characters";
            else if (name == "CHARACTER")
                name = "Character";
            else if (name == "TRANSFORM")
                name = "Transform";
            else if (name == "LAYERS")
                name = "Layers";
            else if (name == "SHOT")
                name = "Shot settings";
            else
                continue;
            l->setText(name);
            l->setStyleSheet("background:transparent;color:#e1e6ed;font:600 14px 'Segoe UI';border:none;");
        }
        for (auto ed : box->findChildren<QLineEdit *>())
            if (!qobject_cast<QAbstractSpinBox *>(ed->parentWidget()))
            {
                ed->setStyleSheet("QLineEdit{font:12px 'Segoe UI';background:#171a20;border:1px solid "
                                  "#383e49;color:#d2dae6;padding:4px;border-radius:3px;}");
            }
        for (auto button : box->findChildren<QPushButton *>())
        {
            if (button->text().contains("SAVE SHOT"))
                button->setText("Save shot");
            else if (button->text().contains("SET DEFAULT"))
                button->setText("Set default");
            else if (button->text().contains("Add to Shot"))
                button->setText("Add to shot");
            else if (button == c->newShotButton())
                button->setText("+ New");
            else if (button == c->saveShotButton())
                button->setText("Save");
            else if (button == c->deleteShotButton())
                button->setText("Delete");
            else
                continue;
            button->setMinimumHeight(26);
            button->setStyleSheet(
                R"(QPushButton{background:#373d47;color:#e4e9f1;font:600 12px 'Segoe UI';border-radius:3px;padding:3px 6px;}
            QPushButton#SaveBtn{background:#83bbff;color:#122030;} QPushButton:hover{background:#52617a;color:white;})");
        }
    }
    c->layerList()->setStyleSheet(
        "QListWidget{background:#191c21;border:0;} QListWidget::item{background:#262a31;padding:3px;} "
        "QListWidget::item:selected{background:#374f6c;}");
    c->libraryTabs()->setStyleSheet(
        "QTabBar::tab{font:600 12px 'Segoe UI';color:#a6b0be;border:0;padding:7px 12px;background:#1c1f24;} "
        "QTabBar::tab:selected{color:white;background:#2a303a;border-bottom:2px solid #86bfff;}");
    c->shotsColumn()->setMinimumWidth(260);
    for (auto split : {work, main, right, left})
        if (split)
        {
            split->setHandleWidth(4);
            split->setStyleSheet("QSplitter::handle{background:#101216;}QSplitter::handle:hover{background:#7196c1;}");
        }
}
// Keep the original Match controls. Use the state color on the edge of each row.
class MatchSkin : public QObject
{
  public:
    using QObject::QObject;
    bool eventFilter(QObject *o, QEvent *e) override
    {
        if (e->type() != QEvent::StyleChange && e->type() != QEvent::Show)
            return false;
        auto w = static_cast<QFrame *>(o);
        auto css = w->styleSheet();
        if (!css.contains("border: 1px solid "))
            return false;
        css.replace(QRegularExpression("background: #[a-fA-F0-9]+; border: 1px solid "),
                    "background: #242830; border: none; border-left: 3px solid ");
        if (css != w->styleSheet())
            w->setStyleSheet(css);
        return false;
    }
};
// Keep the live script and waveforms mounted. The buttons act on the one shared drawer.
void asCommands(Toolbar &tools, int fontSize = 12)
{
    tools.header->setStyleSheet(QStringLiteral(R"(#ModeHeader{background:#1b1e23;border-bottom:1px solid #101216;}
    #ModeHeader QPushButton{font:600 %1px 'Segoe UI';background:#292d34;border:1px solid #393e46;border-radius:3px;padding:0 12px;color:#d9dee5;}
    #ModeHeader QPushButton:hover{background:#383f4b;} #ModeHeader QPushButton:checked{color:#bddcff;border-color:#54759b;background:#304359;})").arg(fontSize));
    tools.bar->setSpacing(6);
    for (auto b : tools.buttons)
        b->setFixedHeight(29);
}
class AudioRows : public QObject
{
    AudioSync *audio;
    Placeholder *draft;
    QStackedWidget *voiceTools;
    MatchSkin *skin;
    QTimer refresh;
    QSet<QWidget *> watched;
    void setup(QFrame *w)
    {
        if (!watched.contains(w))
        {
            watched.insert(w);
            w->installEventFilter(skin);
            for (auto button : w->findChildren<QPushButton *>())
            {
                const auto text = button->text();
                if (text.contains("CONFIRMED"))
                    button->setStyleSheet(
                        "QPushButton{border:1px solid #38675a;background:#263f39;color:#94d6b9;font:600 11px 'Segoe "
                        "UI';border-radius:2px;}QPushButton:hover{background:#325848;}");
                else if (text.endsWith("CONFIRM"))
                    button->setStyleSheet(
                        "QPushButton{border:1px solid #53759b;background:#304359;color:#c3dfff;font:600 11px 'Segoe "
                        "UI';border-radius:2px;}QPushButton:hover{background:#425d7d;}");
            }
            connect(w, &QObject::destroyed, this, [this, w] { watched.remove(w); });
        }
    }
    void updateRows()
    {
        const auto &ss = audio->audioSessions()->current();
        if (!ss.script)
            return;
        auto list = audio->scriptListWidget();
        QHash<int, const ScriptLine *> lines;
        QSet<int> recorded;
        for (auto &l : ss.script->lines)
            lines.insert(l.lineNumber, &l);
        for (auto &c : ss.clips)
            if (c.matchState > 0)
                recorded.insert(c.scriptLineNumber);
        for (int i = 0; i < list->count(); ++i)
        {
            auto frame = qobject_cast<QFrame *>(list->itemWidget(list->item(i)));
            if (!frame || !frame->objectName().startsWith("leftCard_"))
                continue;
            setup(frame);
            int n = frame->objectName().mid(9).toInt();
            auto button = frame->findChild<QPushButton *>("TempVoice");
            if (!lines.contains(n) || recorded.contains(n))
            {
                if (button)
                    button->hide();
                continue;
            }
            if (!button)
            {
                button = new QPushButton;
                button->setObjectName("TempVoice");
                button->setToolTip("Make a temporary read for this unvoiced line");
                button->setStyleSheet("QPushButton{background:#3d362b;color:#f5cf96;border:1px solid "
                                      "#715a3e;border-radius:3px;margin-right:6px;padding:4px "
                                      "8px;}QPushButton:hover{background:#56472f;}");
                frame->layout()->addWidget(button);
                connect(button, &QPushButton::clicked, this, [this, n, frame, list] {
                    for (int j = 0; j < list->count(); ++j)
                        if (list->itemWidget(list->item(j)) == frame)
                        {
                            list->setCurrentRow(j);
                            break;
                        }
                    draft->selectLine(n);
                    voiceTools->setCurrentWidget(draft);
                    audio->showVoiceGenerationPanel();
                });
            }
            button->setText(draft->badge(*lines[n]));
            button->show();
        }
        for (auto frame : audio->findChildren<QFrame *>(QRegularExpression("^scriptCard_")))
        {
            setup(frame);
            int n = frame->objectName().mid(11).toInt();
            if (!lines.contains(n) || recorded.contains(n))
                continue;
            for (auto label : frame->findChildren<QLabel *>())
            {
                if (label->text() != "No audio assigned" && !label->property("tempHint").toBool())
                    continue;
                label->setProperty("tempHint", true);
                auto badge = draft->badge(*lines[n]);
                label->setText(badge.endsWith("…") ? "No recording assigned" : badge + "    ·    Awaiting recording");
            }
        }
    }
    bool eventFilter(QObject *, QEvent *e) override
    {
        if (e->type() == QEvent::ChildAdded || e->type() == QEvent::Show)
            refresh.start();
        return false;
    }

  public:
    AudioRows(AudioSync *a, Placeholder *d, QStackedWidget *v)
        : QObject(a), audio(a), draft(d), voiceTools(v), skin(new MatchSkin(this))
    {
        refresh.setSingleShot(true);
        refresh.setInterval(0);
        connect(&refresh, &QTimer::timeout, this, [this] { updateRows(); });
        draft->changed = [this] { updateRows(); };
        audio->scriptListWidget()->viewport()->installEventFilter(this);
        connect(audio, &AudioSync::syncCompleted, this, [this] { refresh.start(); });
        connect(audio, &AudioSync::voiceContextChanged, this, [this] { refresh.start(); });
        updateRows();
        audio->scriptListWidget()->doItemsLayout();
    }
};
Placeholder *scriptTools(MainWindow &mw, const QString &directory)
{
    auto a = mw.audioSync();
    Toolbar tools(a, "AudioIconRail", "Script Sync",
                  {"Script…", "Import media…", "Transcribe…", "Filter lines", "Voice Generator", "Settings"});
    asCommands(tools);
    tools.bar->insertStretch(4);
    delete tools.bar->takeAt(tools.bar->count() - 1);
    for (int i = 0; i < 3; i++)
        tools.buttons[i]->hide();
    auto title = new QLabel;
    title->setStyleSheet("background:transparent;font:13px 'Segoe UI';color:#bac5d2;");
    tools.bar->insertWidget(1, title);
    auto rename = [=] {
        title->setText(QFontMetrics(title->font()).elidedText(a->activeScriptName(), Qt::ElideRight, 250));
    };
    rename();
    QObject::connect(a, &AudioSync::voiceContextChanged, a, rename);
    QObject::connect(a, &AudioSync::scriptLoaded, a, rename);
    auto generator = a->findChild<VoiceGenerationPanel *>();
    auto side = qobject_cast<QStackedWidget *>(generator->parentWidget());
    auto sources = new SourceSidebar(a, side);
    // Keep waveform edits at a stable width. Optional tools open below the script.
    auto drawer = side->parentWidget();
    auto scriptList = a->scriptListWidget();
    scriptList->setResizeMode(QListView::Adjust);
    auto column = static_cast<QVBoxLayout *>(scriptList->parentWidget()->layout());
    auto scroll = new QScrollArea;
    scroll->setObjectName("ScriptToolsScroll");
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    scroll->setWidget(side);
    side->show();
    drawer->layout()->addWidget(scroll);
    drawer->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    column->addWidget(drawer, 2);
    drawer->hide();

    // Split the full-height source column from the existing script/waveform
    // workspace, keeping the latter's internal splitter and drawer intact.
    auto panels = tools.content->layout();
    auto editor = panels->itemAt(panels->count() - 1)->widget();
    auto split = new QSplitter(Qt::Horizontal);
    split->setObjectName("ScriptSourceSplit");
    split->addWidget(sources);
    split->addWidget(editor);
    split->setChildrenCollapsible(false);
    split->setStretchFactor(0, 0);
    split->setStretchFactor(1, 1);
    split->setHandleWidth(6);
    split->setStyleSheet("QSplitter#ScriptSourceSplit::handle{background:#111317;}"
                         "QSplitter#ScriptSourceSplit::handle:hover{background:#7196c1;}");
    split->handle(1)->setToolTip("Drag to resize scripts and recordings");
    panels->addWidget(split);
    const auto widthKey = QStringLiteral("ScriptSync/SourceWidth");
    const int width = rt::appSettings().value(widthKey, 324).toInt();
    split->setSizes({qMax(sources->minimumWidth(), width), 900});
    auto saveWidth = new QTimer(split);
    saveWidth->setSingleShot(true);
    saveWidth->setInterval(200);
    QObject::connect(split, &QSplitter::splitterMoved, saveWidth, [saveWidth] { saveWidth->start(); });
    QObject::connect(saveWidth, &QTimer::timeout, sources, [sources, widthKey] {
        rt::appSettings().setValue(widthKey, sources->width());
    });
    QObject::connect(side, &QStackedWidget::currentChanged, drawer, [=](int mode) {
        scroll->verticalScrollBar()->setValue(0);
        column->setStretchFactor(drawer, mode == 3 ? 1 : 2);
    });
    auto index = side->indexOf(generator);
    auto voiceTools = new QStackedWidget;
    auto draft = new Placeholder(a, directory);
    side->removeWidget(generator);
    voiceTools->addWidget(generator);
    voiceTools->addWidget(draft);
    side->insertWidget(index, voiceTools);
    auto voice = tools.buttons[4];
    voice->setObjectName("VoiceTools");
    QObject::connect(voice, &QPushButton::pressed, a, [=] {
        if (!voice->isChecked())
            voiceTools->setCurrentWidget(generator);
    });
    QObject::connect(a, &AudioSync::voiceLineRequested, a, [=] { voiceTools->setCurrentWidget(generator); });
    new AudioRows(a, draft, voiceTools);
    return draft;
}
} // namespace review
