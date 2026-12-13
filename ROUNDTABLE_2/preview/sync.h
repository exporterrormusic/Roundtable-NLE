#pragma once
#include "trim.h"
#include "views.h"

// This review starts after matching. The candidate and confirmed states live in
// Sync, independently of timeline undo and of manually placed copies.
class SyncPanel final : public QWidget
{
    Timeline *t;
    struct Match
    {
        Shot clip;
        bool recorded = true, confirmed = true;
    };
    QList<Match> matches;
    QLabel *title = label("", "h"), *text = label(""), *source = label("", "sub"), *delta = label("", "time"),
           *effect = label(""), *summary = label("", "sub");
    int rowIndex = 2;
    bool loading = false;
    int linkedIndex() const
    {
        return t->linked(rowIndex + 1);
    }
    bool applied(int row) const
    {
        int i = t->linked(row + 1);
        if (i < 0)
            return false;
        auto &s = t->shots[i];
        auto &m = matches[row];
        return m.recorded && !s.placeholder && s.take == m.clip.take && s.length == m.clip.length &&
               s.sourceIn == m.clip.sourceIn;
    }

  public:
    QTableWidget *table = new QTableWidget(8, 5);
    QPushButton *confirm = button("Confirm", "action"), *apply = button("Update in place", "action"),
                *append = button("Put new clip at end", "action"), *reserve = button("Insert placeholder", "action");
    QSpinBox *in = new QSpinBox, *out = new QSpinBox;
    TrimRange *wave = new TrimRange(in, out);
    explicit SyncPanel(Timeline *timeline) : t(timeline)
    {
        for (auto s : t->shots)
            matches.append(Match{s});
        Shot missing{0, 90, 4, "Chime", "Give me a moment to check the notes."};
        missing.lineId = 5;
        matches.insert(4, Match{missing, false, false});
        auto &m = matches[2];
        m.clip.take = 2;
        m.clip.sourceIn = 18;
        m.clip.length += 60;
        auto layout = column(this, 0, 5);
        auto script = new QWidget;
        auto left = column(script, 6, 5);
        auto status = row(4);
        status->addWidget(label("Roundtable Talk   /   Opening", "h"));
        status->addSpacing(18);
        auto search = new QLineEdit;
        search->setPlaceholderText("Find dialogue or speaker");
        search->setMaximumWidth(280);
        status->addWidget(search);
        connect(search, &QLineEdit::textChanged, this, [this](QString text) {
            for (int i = 0; i < matches.size(); i++)
                table->setRowHidden(
                    i, !(matches[i].clip.actor + " " + matches[i].clip.line).contains(text, Qt::CaseInsensitive));
        });
        status->addStretch();
        status->addWidget(summary);
        left->addLayout(status);
        table->setHorizontalHeaderLabels({"Line", "Speaker", "Script", "Match", "Timeline"});
        table->verticalHeader()->hide();
        table->setShowGrid(false);
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->setSelectionMode(QAbstractItemView::SingleSelection);
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setAlternatingRowColors(true);
        table->setWordWrap(false);
        table->setFocusPolicy(Qt::StrongFocus);
        table->setStyleSheet(R"(
          QTableWidget {border:none; background:#202123;alternate-background-color:#242528;outline:0;}
          QHeaderView::section {background:#2c2d31;color:#bfc3cc;border:0;border-right:1px solid #191a1d;padding:5px;}
          QTableWidget::item {padding:4px;border-bottom:1px solid #161719;}
          QTableWidget::item:selected {background:#344e6e;color:white;}
        )");
        auto h = table->horizontalHeader();
        h->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        table->setColumnWidth(0, 48);
        table->setColumnWidth(1, 140);
        h->setSectionResizeMode(2, QHeaderView::Stretch);
        table->setColumnWidth(3, 164);
        table->setColumnWidth(4, 134);
        table->verticalHeader()->setDefaultSectionSize(36);
        for (int i = 0; i < matches.size(); ++i)
        {
            for (int c = 0; c < 5; c++)
                table->setItem(i, c, new QTableWidgetItem);
            table->item(i, 0)->setText(QString("%1").arg(i + 1, 2, 10, QChar('0')));
            table->item(i, 1)->setText(matches[i].clip.actor);
            table->item(i, 2)->setText(matches[i].clip.line);
            table->item(i, 2)->setToolTip(matches[i].clip.line);
        }
        left->addWidget(table);
        layout->addWidget(panel(script, "Script && Takes"), 1);
        auto detail = new QWidget;
        auto right = column(detail, 12, 7);
        auto headings = row(0, 16);
        headings->addWidget(title);
        text->setWordWrap(true);
        headings->addWidget(text, 1);
        headings->addWidget(source);
        right->addLayout(headings);
        right->addWidget(wave, 1);
        auto trim = row();
        trim->addWidget(label("In"));
        trim->addWidget(in);
        trim->addSpacing(6);
        trim->addWidget(label("Out"));
        trim->addWidget(out);
        trim->addStretch();
        trim->addWidget(confirm);
        right->addLayout(trim);
        for (auto sb : {in, out})
        {
            sb->setRange(0, 600);
            sb->setButtonSymbols(QAbstractSpinBox::NoButtons);
            sb->setSuffix(" f");
            sb->setMinimumWidth(77);
            sb->setKeyboardTracking(false);
            sb->setStyleSheet("QSpinBox {background:#242e3c; color:#88bfff;}");
        }
        auto divider = new QFrame;
        divider->setObjectName("section");
        divider->setFixedHeight(2);
        right->addWidget(divider);
        auto result = row(0, 16);
        result->addWidget(delta);
        effect->setWordWrap(true);
        result->addWidget(effect, 1);
        auto commands = row();
        commands->addWidget(reserve);
        commands->addStretch();
        commands->addWidget(append);
        commands->addWidget(apply);
        apply->setStyleSheet("QPushButton:enabled {background:#2766aa;color:white;border:1px solid #4687c8;}"
                             "QPushButton:hover {background:#3576ba;} QPushButton:pressed {background:#1c528e;}");
        result->addLayout(commands);
        right->addLayout(result);
        detail->setMinimumWidth(392);
        layout->addWidget(panel(detail, "Take editor"));
        table->setCurrentCell(rowIndex, 0);
        connect(table, &QTableWidget::currentCellChanged, this, [this](int i, int, int, int) {
            if (i < 0)
                return;
            rowIndex = i;
            reload();
        });
        auto trimChanged = [this] {
            if (loading)
                return;
            auto &m = matches[rowIndex];
            in->setMaximum(out->value() - 1);
            out->setMinimum(in->value() + 1);
            m.clip.sourceIn = in->value();
            m.clip.length = out->value() - in->value();
            if (out->value() > 240)
                wave->reframe(out->value());
            m.confirmed = false;
            refresh();
        };
        connect(in, &QSpinBox::valueChanged, this, trimChanged);
        connect(out, &QSpinBox::valueChanged, this, trimChanged);
        connect(confirm, &QPushButton::clicked, this, [this] {
            auto &m = matches[rowIndex];
            if (!m.recorded)
            {
                m.recorded = true;
                m.clip.length = 120;
                reload();
            }
            else
            {
                m.confirmed = true;
                refresh();
            }
        });
        auto place = [this](bool copy, bool blank) {
            auto s = matches[rowIndex].clip;
            s.placeholder = blank;
            if (blank)
                s.length = 90;
            t->place(s, copy);
            refresh();
        };
        connect(apply, &QPushButton::clicked, this, [place] { place(false, false); });
        connect(append, &QPushButton::clicked, this, [place] { place(true, false); });
        connect(reserve, &QPushButton::clicked, this, [place] { place(false, true); });
        reload();
    }
    void reload()
    {
        loading = true;
        auto &s = matches[rowIndex].clip;
        in->setMaximum(599);
        out->setMinimum(1);
        in->setValue(s.sourceIn);
        out->setValue(s.sourceIn + s.length);
        in->setMaximum(out->value() - 1);
        out->setMinimum(in->value() + 1);
        wave->reframe(out->value());
        loading = false;
        refresh();
    }
    void refresh()
    {
        int ready = 0, missing = 0;
        for (int i = 0; i < matches.size(); i++)
        {
            auto &m = matches[i];
            const int n = t->linked(i + 1);
            bool same = applied(i);
            QString state = !m.recorded                        ? "Unrecorded"
                            : !m.confirmed                     ? "Check trim"
                            : same                             ? "Synced"
                            : n < 0 || t->shots[n].placeholder ? "Confirmed"
                                                               : "Retake ready";
            ready += m.confirmed && !same;
            missing += !m.recorded;
            table->item(i, 3)->setText(state);
            table->item(i, 3)->setForeground(!m.recorded ? QColor("#ecba76")
                                             : same      ? QColor("#9bc5ae")
                                                         : QColor("#7fbcff"));
            table->item(i, 4)->setText(n < 0                     ? "Skipped"
                                       : t->shots[n].placeholder ? "Placeholder"
                                                                 : tc(t->shots[n].start));
        }
        summary->setText(QString("%1 ready to sync     %2 unrecorded").arg(ready).arg(missing));
        const auto &m = matches[rowIndex];
        auto &s = m.clip;
        int n = linkedIndex();
        bool blank = n >= 0 && t->shots[n].placeholder;
        bool same = applied(rowIndex);
        title->setText(QString("Line %1    /    %2").arg(rowIndex + 1, 2, 10, QChar('0')).arg(s.actor));
        text->setText(s.line);
        source->setText(m.recorded ? QString("Take %1     /     %2.wav     /     30 fps")
                                         .arg(s.take)
                                         .arg(s.take == 2 ? "Retakes" : "Session")
                                   : "No recording matched");
        wave->setVisible(m.recorded);
        wave->update();
        in->setVisible(m.recorded);
        out->setVisible(m.recorded);
        for (auto l : findChildren<QLabel *>())
            if (l->text() == "In" || l->text() == "Out")
                l->setVisible(m.recorded);
        confirm->setText(!m.recorded ? "Simulate new recording" : m.confirmed ? "Confirmed" : "Confirm trim");
        confirm->setEnabled(!m.confirmed);
        bool can = m.confirmed && !same;
        reserve->setVisible(!m.recorded && n < 0);
        apply->setVisible(can);
        append->setVisible(can);
        apply->setText(n < 0 ? "Insert in script order" : blank ? "Fill placeholder" : "Update in place");
        if (!m.recorded)
        {
            delta->setText(blank ? "Reserved   •   3 seconds" : "No time reserved");
            effect->setText(blank ? "The amber region holds this line’s place. Add a recording when ready."
                                  : "Leave this line out, or reserve three seconds now. Later shots and their graphics "
                                    "move together.");
        }
        else if (same)
        {
            delta->setText("On timeline   •   " + tc(s.length));
            effect->setText("Change the source In or Out and confirm the trim to update this line.");
        }
        else
        {
            const int old = n < 0 ? 0 : t->shots[n].length;
            delta->setText(tc(old) + "   →   " + tc(s.length) + "     " + (s.length >= old ? "+" : "") +
                           QString::number((s.length - old) / 30., 'f', 2) + " s");
            effect->setText(
                !m.confirmed
                    ? "Check the source range, then confirm this take."
                    : (n < 0 ? QString("Insert the show’s default shot. ")
                             : QString("Keep %1 at %2%. ").arg(t->assets[t->shots[n].image]).arg(t->shots[n].scale)) +
                          "Update moves later clips and attached graphics. Append leaves the edit intact.");
        }
        for (auto &a : t->shots)
            if (a.manual && a.lineId == s.lineId && a.take == s.take && a.length == s.length &&
                a.sourceIn == s.sourceIn)
            {
                append->hide();
                if (can)
                    effect->setText("Copy at " + tc(a.start) +
                                    ". The original is unchanged. Updating in place will keep the separate copy.");
                break;
            }
    }
};
