#include "studio.h"
#include "style.h"
#include "sync.h"
#include <QTest>

// Throwaway editing surface. Never opens a production project or persists preferences.
class Review final : public QWidget
{
  public:
    Timeline *t = new Timeline;
    SyncPanel *matching = new SyncPanel(t);
    QStackedWidget *workspaces = new QStackedWidget;
    Characters *characters = new Characters(t);
    Builder *builder = new Builder(t);
    enum Page
    {
        Library,
        Shots,
        Sync,
        Editing
    };
    QStringList titles = {"Characters", "Shot Builder", "Script Sync", "Timeline"};
    QList<QPushButton *> tabs;
    QMenu *seq = nullptr;
    QLabel *hint = label("", "sub");
    QSlider *scrub = new QSlider(Qt::Horizontal);
    QList<QPair<QSpinBox *, int Shot::*>> fields;
    QLabel *total = label("", "sub");
    Screen *source = new Screen, *program = new Screen;
    QTreeWidget *bin = new QTreeWidget;
    QComboBox *shotChoice = new QComboBox;
    QSpinBox *scale = new QSpinBox;
    Meter *meter = new Meter;
    QLabel *clock = label("", "time"), *time = label("", "time"), *who = label("", "h"), *duration = label("", "sub");
    QPushButton *play = button("▶", "transport"), *snapping = button("Snap   N");
    QSplitter *rows = new QSplitter(Qt::Vertical), *upper = new QSplitter, *lower = new QSplitter;
    QTabWidget *left = nullptr, *right = nullptr, *sequence = nullptr, *media = nullptr;
    QTimer timer;
    QElapsedTimer elapsed;
    int base = 0;
    QList<Shot> lastShots;
    int lastSelected = -1;

    Review()
    {
        setObjectName("root");
        setWindowTitle("Roundtable 2   —   Workspace preview   /   Sample episode");
        setMinimumSize(1040, 660);
        auto root = column(this, 3, 3);
        auto top = new QWidget;
        top->setObjectName("top");
        auto bar = row(9, 8);
        top->setLayout(bar);
        bar->addWidget(label("Rt", "brand"));
        auto menus = new QMenuBar;
        bar->addWidget(menus);
        auto file = menus->addMenu("&File");
        file->addAction("Close preview", QKeySequence::Quit, this, &QWidget::close);
        auto edit = menus->addMenu("&Edit");
        edit->addAction("Undo", QKeySequence("Ctrl+Z"), this, [this] { t->undo(); });
        edit->addAction("Redo", QKeySequence("Ctrl+Shift+Z"), this, [this] { t->undo(true); });
        seq = menus->addMenu("&Sequence");
        seq->addAction("Play / Pause", QKeySequence("Space"), this, [this] { toggle(); });
        seq->addAction("Toggle snapping", QKeySequence("N"), snapping, &QPushButton::click);
        seq->addAction("Go to start", QKeySequence("Home"), this, [this] { seek(0); });
        seq->addAction("Go to end", QKeySequence("End"), this, [this] { seek(t->end - 1); });
        auto win = menus->addMenu("&Window");
        bar->addStretch();
        auto rail = new QWidget;
        rail->setFixedWidth(52);
        auto railLayout = column(rail, 3, 9);
        const int icons[] = {0xE77B, 0xE8B2, 0xE9D9, 0xE9F9};
        for (int i = 0; i < titles.size(); i++)
        {
            auto b = button(QString(QChar(ushort(icons[i]))), "rail");
            b->setAccessibleName(titles[i]);
            b->setFixedSize(46, 46);
            tabs << b;
            b->setCheckable(true);
            b->setFocusPolicy(Qt::NoFocus);
            railLayout->addWidget(b);
            int key = QList<int>{4, 2, 3, 1}[i];
            auto action =
                win->addAction(titles[i], QKeySequence("Ctrl+" + QString::number(key)), this, [this, i] { page(i); });
            b->setToolTip(titles[i] + "   " + action->shortcut().toString());
            connect(b, &QPushButton::clicked, action, &QAction::trigger);
        }
        win->addSeparator();
        win->addAction("Reset timeline panels", this, [this] { resetSizes(); });
        bar->addStretch();
        bar->addWidget(label("Roundtable Talk", "sub"));
        auto help = button("Preview guide", "action");
        bar->addWidget(help);
        connect(help, &QPushButton::clicked, this, [this] {
            QMessageBox::information(
                this, "Workspace preview",
                "Characters previews the download library. Shot Builder sets defaults for new lines.\n\n"
                "In Script Sync, try the longer retake on line 03 or reserve line 05. Double-click a linked line to "
                "see it on Timeline.\n\n"
                "On Timeline, press Space to play stills. Drag the ruler to scrub or move a V2 clip within its gap. "
                "Right-click a V2 clip to replace its shot. Ctrl+Z undoes edits.\n\n"
                "Local sample only. No network or project changes.");
        });
        root->addWidget(top);
        railLayout->addStretch();
        auto surface = row();
        surface->addWidget(rail);
        surface->addWidget(workspaces, 1);
        root->addLayout(surface, 1);
        workspaces->addWidget(characters);
        workspaces->addWidget(builder);
        workspaces->addWidget(matching);
        workspaces->addWidget(rows);
        rows->addWidget(upper);
        rows->addWidget(lower);
        connect(characters->open, &QPushButton::clicked, this, [this] {
            builder->presets->setCurrentRow(characters->list->currentRow());
            page(Shots);
        });
        connect(matching->table, &QTableWidget::cellDoubleClicked, this, [this](int i, int) {
            int j = t->linked(i + 1);
            if (j >= 0)
            {
                t->select(j);
                page(Editing);
            }
        });
        for (auto s : {rows, upper, lower})
        {
            s->setHandleWidth(5);
            s->setChildrenCollapsible(false);
        }

        auto src = new QWidget;
        auto sl = column(src, 6, 6);
        sl->addWidget(source, 1);
        auto sb = row(6);
        auto sourceIndex = label("Session.wav", "sub");
        sb->addWidget(sourceIndex);
        sb->addStretch();
        sb->addWidget(label("Full recording", "sub"));
        sl->addLayout(sb);
        left = panel(src, "Source");
        upper->addWidget(left);

        t->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(t, &QWidget::customContextMenuRequested, this, [this](QPoint pos) {
            if (pos.y() < t->ruler + t->track() || pos.y() >= t->ruler + t->track() * 2)
                return;
            for (int i = 0; i < t->shots.size(); i++)
            {
                auto s = t->shots[i];
                if (pos.x() < t->xpos(s.start) || pos.x() >= t->xpos(s.start + s.length))
                    continue;
                t->select(i);
                QMenu menu;
                menu.addSection("Replace shot");
                for (int j = 0; j < t->assets.size(); j++)
                {
                    auto a = menu.addAction(QIcon(t->stills[j]), t->assets[j], this, [this, j] { changeImage(j); });
                    a->setCheckable(true);
                    a->setChecked(j == s.image);
                }
                menu.exec(t->mapToGlobal(pos));
                return;
            }
        });
        auto out = new QWidget;
        auto pl = column(out, 6, 5);
        pl->addWidget(program, 1);
        pl->addWidget(scrub);
        connect(scrub, &QSlider::valueChanged, this, [this](int f) { seek(f); });
        auto pb = row(6, 3);
        pb->addWidget(clock);
        pb->addStretch();
        auto transport = [&](QString text, QString hint, auto fn) {
            auto b = button(text, "transport");
            b->setToolTip(hint);
            pb->addWidget(b);
            connect(b, &QPushButton::clicked, this, fn);
        };
        transport("⏮", "Previous shot", [this] {
            int f = 0;
            for (auto &s : t->shots)
                if (s.start < t->head)
                    f = s.start;
            seek(f);
        });
        transport("◁", "Previous frame", [this] { seek(t->head - 1); });
        play->setToolTip("Play / Pause   Space");
        pb->addWidget(play);
        connect(play, &QPushButton::clicked, this, [this] { toggle(); });
        transport("▷", "Next frame", [this] { seek(t->head + 1); });
        transport("⏭", "Next shot", [this] {
            for (auto &s : t->shots)
                if (s.start > t->head)
                {
                    seek(s.start);
                    return;
                }
            seek(t->end - 1);
        });
        pb->addStretch();
        pb->addWidget(total);
        pl->addLayout(pb);
        upper->addWidget(panel(out, "Program Monitor   /   Opening"));

        auto properties = new QWidget;
        auto ins = column(properties, 9, 8);
        ins->addWidget(who);
        ins->addWidget(duration);
        auto section = [&](QString text) {
            auto band = label("   " + text);
            band->setObjectName("section");
            band->setFixedHeight(24);
            ins->addWidget(band);
        };
        auto control = [&](QString name, int Shot::*key, int lo, int hi, int initial, QString unit = {},
                           QSpinBox *field = nullptr) {
            auto line = row(6, 5);
            line->addWidget(label(name));
            line->addStretch();
            if (!field)
                field = new QSpinBox;
            fields.append({field, key});
            field->setRange(lo, hi);
            field->setValue(initial);
            field->setSuffix(unit);
            field->setKeyboardTracking(false);
            field->setButtonSymbols(QAbstractSpinBox::NoButtons);
            field->setFixedWidth(82);
            field->setObjectName("number");
            connect(field, &QSpinBox::valueChanged, this, [this, key](int v) {
                auto s = t->shots[t->selected];
                s.*key = v;
                t->edit(s);
            });
            line->addWidget(field);
            auto reset = button("↺");
            reset->setToolTip("Reset " + name);
            connect(reset, &QPushButton::clicked, this, [field, initial] { field->setValue(initial); });
            line->addWidget(reset);
            ins->addLayout(line);
        };
        section("fx    Motion");
        ins->setSpacing(4);
        control("Position X", &Shot::x, -1920, 3840, 960);
        control("Position Y", &Shot::y, -1080, 2160, 540);
        control("Scale", &Shot::scale, 50, 200, 100, " %", scale);
        control("Rotation", &Shot::rotation, -360, 360, 0, "°");
        section("fx    Opacity");
        control("Opacity", &Shot::opacity, 0, 100, 100, " %");
        ins->addStretch();
        right = panel(properties, "Effect Controls");
        upper->addWidget(right);
        auto info = new QWidget;
        auto meta = column(info, 12, 9);
        auto description = label("", "h");
        meta->addWidget(description);
        meta->addWidget(label("Video   /   V2     •     30 fps", "sub"));
        auto locate = button("Go to selected clip", "action");
        meta->addWidget(label("Shot", "h"));
        shotChoice->addItems(t->assets);
        meta->addWidget(shotChoice);
        connect(shotChoice, &QComboBox::activated, this, [this](int i) { changeImage(i); });
        meta->addWidget(locate);
        meta->addStretch();
        connect(locate, &QPushButton::clicked, this, [this] { seek(t->shots[t->selected].start); });
        right->addTab(info, "Properties");
        connect(right, &QTabWidget::currentChanged, this, [this, description] { description->setText(who->text()); });
        description->setObjectName("description");

        auto library = new QWidget;
        auto lib = column(library, 5, 6);
        auto search = new QLineEdit;
        search->setPlaceholderText("Search project");
        lib->addWidget(search);
        bin->setHeaderLabels({"Name", "Duration"});
        bin->header()->setStretchLastSection(false);
        bin->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        bin->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        bin->setRootIsDecorated(true);
        bin->setStyleSheet(
            "QTreeWidget{border:0;outline:none;}QTreeWidget::item{height:25px;}QTreeWidget::item:selected{background:#"
            "354b66;}QHeaderView::section{background:#242527;border:none;padding:5px;color:#adaeb5;}");
        auto folder = [&](QString title, QStringList files) {
            auto group = new QTreeWidgetItem(bin, QStringList{title});
            group->setIcon(0, style()->standardIcon(QStyle::SP_DirIcon));
            for (auto name : files)
            {
                auto item =
                    new QTreeWidgetItem(group, QStringList{name, name == "Opening" ? tc(t->end) : "00:00:32:00"});
                item->setIcon(
                    0, style()->standardIcon(name.endsWith(".wav") ? QStyle::SP_MediaVolume : QStyle::SP_FileIcon));
            }
            group->setExpanded(true);
        };
        folder("Sequences", {"Opening"});
        folder("Raw Audio", {"Session.wav", "Retakes.wav"});
        folder("Music", {"Opening theme.wav", "Discussion bed.wav"});
        source->still = QPixmap(960, 540);
        source->still.fill(QColor("#151618"));
        {
            QPainter p(&source->still);
            p.setPen(QColor("#6dc8a7"));
            for (int x = 0; x < 960; x++)
            {
                int v = int(135 * std::abs(std::sin(x * .065) * std::sin(x * x * .053)));
                for (int y : {138, 402})
                    p.drawLine(x, y - v, x, y + v);
            }
        }
        source->setToolTip("Open a full recording from the Project Bin");
        connect(bin, &QTreeWidget::itemDoubleClicked, this, [this, sourceIndex](QTreeWidgetItem *item, int) {
            if (!item->parent())
                return;
            if (item->text(0) == "Opening")
            {
                seek(0);
                return;
            }
            sourceIndex->setText(item->text(0));
            source->update();
        });
        connect(search, &QLineEdit::textChanged, this, [this](QString term) {
            for (int i = 0; i < bin->topLevelItemCount(); i++)
            {
                auto group = bin->topLevelItem(i);
                bool any = false;
                for (int j = 0; j < group->childCount(); j++)
                {
                    auto item = group->child(j);
                    bool match = group->text(0).contains(term, Qt::CaseInsensitive) ||
                                 item->text(0).contains(term, Qt::CaseInsensitive);
                    item->setHidden(!match);
                    any |= match;
                }
                group->setHidden(!any);
                if (!term.isEmpty())
                    group->setExpanded(true);
            }
        });
        lib->addWidget(bin);
        media = panel(library, "Project Bin");
        lower->addWidget(media);

        auto editor = new QWidget;
        auto ed = column(editor, 3, 2);
        auto tools = row(6, 7);
        tools->addWidget(time);
        tools->addSpacing(10);
        snapping->setCheckable(true);
        snapping->setChecked(true);
        connect(snapping, &QPushButton::toggled, this, [this](bool v) { t->snap = v; });
        tools->addWidget(snapping);
        auto undo = button("Undo"), redo = button("Redo");
        tools->addWidget(undo);
        tools->addWidget(redo);
        connect(undo, &QPushButton::clicked, this, [this] { t->undo(); });
        connect(redo, &QPushButton::clicked, this, [this] { t->undo(true); });
        tools->addStretch();
        tools->addWidget(label("1920 × 1080     30 fps", "sub"));
        ed->addLayout(tools);
        ed->addWidget(t, 1);
        sequence = panel(editor, "Opening");
        lower->addWidget(sequence);
        lower->addWidget(meter);
        auto foot = row(7);
        foot->addWidget(label("WORKSPACE PREVIEW", "h"));
        foot->addSpacing(11);
        foot->addWidget(label("Sample stills   •   Simulated audio   •   Changes stay in memory", "sub"));
        foot->addStretch();
        foot->addWidget(hint);
        root->addLayout(foot);
        t->changed = [this] { sync(); };
        connect(&timer, &QTimer::timeout, this, [this] {
            int f = base + int(elapsed.elapsed() * 30 / 1000);
            if (f >= t->end)
                stop();
            if (f != t->head)
                t->seek(f);
        });
        timer.setTimerType(Qt::PreciseTimer);
        new QShortcut(QKeySequence("Esc"), this, [this] {
            t->cancel();
            stop();
        });
        new QShortcut(QKeySequence(Qt::Key_Left), t, [this] { seek(t->head - 1); }, Qt::WindowShortcut);
        new QShortcut(QKeySequence(Qt::Key_Right), t, [this] { seek(t->head + 1); }, Qt::WindowShortcut);
        qApp->installEventFilter(this);
        page(Editing);
        resetSizes();
        sync();
        focusPanel(sequence);
    }
    void focusPanel(QTabWidget *panel)
    {
        for (auto p : findChildren<QTabWidget *>())
        {
            if (p->property("active").toBool() == (p == panel))
                continue;
            p->setProperty("active", p == panel);
            p->style()->unpolish(p);
            p->style()->polish(p);
            p->update();
        }
    }
    bool eventFilter(QObject *obj, QEvent *event) override
    {
        if (event->type() == QEvent::MouseButtonPress)
        {
            if (obj == t)
            {
                stop();
                t->setFocus();
            }
            auto w = qobject_cast<QWidget *>(obj);
            while (w && w != this)
            {
                if (auto p = qobject_cast<QTabWidget *>(w))
                {
                    focusPanel(p);
                    break;
                }
                w = w->parentWidget();
            }
        }
        if (event->type() == QEvent::WindowDeactivate && obj == this)
        {
            t->cancel();
            stop();
        }
        return false;
    }
    void stop()
    {
        timer.stop();
        play->setText("▶");
    }
    void seek(int frame)
    {
        stop();
        t->seek(frame);
    }
    void toggle()
    {
        if (workspaces->currentWidget() != rows)
            return;
        if (timer.isActive())
        {
            stop();
            return;
        }
        play->setText("Ⅱ");
        base = t->head == t->end - 1 ? 0 : t->head;
        elapsed.restart();
        timer.start(12);
    }
    void changeImage(int i)
    {
        auto s = t->shots[t->selected];
        s.image = i;
        t->edit(s);
    }
    void sync()
    {
        clock->setText(tc(t->head));
        time->setText(clock->text());
        meter->frame = t->head;
        meter->update();
        int i = t->current();
        const int asset = i < 0 ? 3 : t->shots[i].image;
        total->setText(tc(t->end));
        {
            QSignalBlocker lock(scrub);
            scrub->setRange(0, t->end - 1);
            scrub->setValue(t->head);
        }
        auto view = i < 0 ? Shot{} : t->shots[i];
        program->xPos = view.x;
        program->yPos = view.y;
        program->rotation = view.rotation;
        program->opacity = view.opacity;
        program->still = t->stills[asset];
        program->zoom = i < 0 ? 100 : t->shots[i].scale;
        program->update();
        if (lastSelected == t->selected && lastShots == t->shots)
            return;
        lastSelected = t->selected;
        lastShots = t->shots;
        const auto &s = t->shots[t->selected];
        matching->refresh();
        for (auto &field : fields)
        {
            QSignalBlocker lock(field.first);
            field.first->setValue(s.*field.second);
        }
        shotChoice->setCurrentIndex(s.image);
        bin->topLevelItem(0)->child(0)->setText(1, tc(t->end));
        who->setText(t->assets[s.image]);
        right->findChild<QLabel *>("description")->setText(who->text());
        duration->setText(tc(s.start) + "   –   " + tc(s.start + s.length));
    }
    void resetSizes()
    {
        rows->setSizes({460, 380});
        upper->setSizes({580, 600, 335});
        lower->setSizes({312, 1100, 72});
    }
    void page(int index)
    {
        stop();
        t->cancel();
        workspaces->setCurrentIndex(index);
        for (int i = 0; i < tabs.size(); i++)
            tabs[i]->setChecked(index == i);
        seq->setEnabled(index == Editing);
        for (auto action : seq->actions())
            action->setEnabled(index == Editing);
        hint->setText(QStringList{"Character library   /   Simulated downloads", "Show defaults   /   Roundtable Talk",
                                  "Double-click a synced line to open it on Timeline",
                                  "Space   Play / Pause       N   Snap       Ctrl+Z   Undo"}[index]);
        if (index == Editing)
        {
            t->setFocus();
            focusPanel(sequence);
        }
        if (index == Sync)
        {
            matching->table->setFocus();
            matching->refresh();
        }
    }
};
#include "checks.h"
int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setStyle("Fusion");
    app.setStyleSheet(QString::fromUtf8(theme));
    Review r;
    if (app.arguments().contains("--test"))
        return checks(r);
    r.showMaximized();
    return app.exec();
}
