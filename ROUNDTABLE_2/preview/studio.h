#pragma once
#include "views.h"

// The review catalog is local. Download actions change only the sample library.
class Characters final : public QWidget
{
    Timeline *t;
    QStringList names = {"Chime", "Crown", "Kilo"};
    QSet<int> installed = {0, 1};
    Screen *portrait = new Screen;
    QLabel *status = label("", "sub");
    QLabel *name = label("", "h");

  public:
    QListWidget *list = new QListWidget;
    QPushButton *download = button("Preview download", "action"), *open = button("Open in Shot Builder", "action");
    explicit Characters(Timeline *timeline) : t(timeline)
    {
        auto content = row(0, 5);
        setLayout(content);
        auto catalog = new QWidget;
        auto catalogLayout = column(catalog, 10, 10);
        auto search = new QLineEdit;
        search->setPlaceholderText("Find character");
        catalogLayout->addWidget(search);
        list->setIconSize({114, 64});
        catalogLayout->addWidget(list);
        for (int i = 0; i < names.size(); i++)
            list->addItem(new QListWidgetItem(QIcon(t->stills[i]), names[i]));
        connect(search, &QLineEdit::textChanged, this, [this](const QString &q) {
            for (int i = 0; i < names.size(); i++)
                list->item(i)->setHidden(!names[i].contains(q, Qt::CaseInsensitive));
        });
        auto catalogPanel = panel(catalog, "Character Library");
        catalogPanel->setMinimumWidth(340);
        content->addWidget(catalogPanel, 1);
        auto viewer = new QWidget;
        auto v = column(viewer, 14, 12);
        auto heading = row();
        heading->addWidget(name);
        heading->addStretch();
        heading->addWidget(status);
        v->addLayout(heading);
        v->addWidget(portrait, 1);
        auto info = row();
        info->addWidget(label("Sample library   /   Downloads are simulated", "sub"));
        info->addStretch();
        info->addWidget(download);
        info->addWidget(open);
        v->addLayout(info);
        content->addWidget(panel(viewer, "Character Preview"), 3);
        connect(list, &QListWidget::currentRowChanged, this, [this] { refresh(); });
        connect(download, &QPushButton::clicked, this, [this] {
            installed.insert(list->currentRow());
            refresh();
        });
        list->setCurrentRow(2);
    }
    void refresh()
    {
        int i = list->currentRow();
        if (i < 0)
            return;
        for (int k = 0; k < names.size(); k++)
            list->item(k)->setText(names[k] + (installed.contains(k) ? "\nInstalled" : "\nAvailable"));
        name->setText(names[i]);
        portrait->still = t->stills[i];
        portrait->update();
        status->setText(installed.contains(i) ? "In sample library" : "Available to download");
        download->setVisible(!installed.contains(i));
        open->setVisible(installed.contains(i));
    }
};

class Builder final : public QWidget
{
    Timeline *t;
    Screen *preview = new Screen;
    QLabel *current = label("", "sub"), *heading = label("", "h");
    QMap<int, int> scales;

  public:
    QListWidget *presets = new QListWidget;
    QSlider *zoom = new QSlider(Qt::Horizontal);
    QPushButton *assign = button("Set as show default", "action");
    explicit Builder(Timeline *timeline) : t(timeline)
    {
        auto content = row(0, 5);
        setLayout(content);
        presets->setIconSize(QSize(108, 61));
        presets->setMinimumWidth(240);
        for (int i = 0; i < t->assets.size(); i++)
            presets->addItem(new QListWidgetItem(QIcon(t->stills[i]), t->assets[i]));
        content->addWidget(panel(presets, "Shot Presets"), 1);
        auto canvas = new QWidget;
        auto v = column(canvas, 10, 8);
        v->addWidget(heading);
        v->addWidget(preview, 1);
        auto controls = row(0, 10);
        auto amount = label("100%", "time");
        amount->setMinimumWidth(52);
        controls->addWidget(label("Scale"));
        controls->addWidget(zoom, 1);
        controls->addWidget(amount);
        zoom->setRange(50, 200);
        auto reset = button("Reset", "action");
        controls->addWidget(reset);
        v->addLayout(controls);
        connect(reset, &QPushButton::clicked, this, [this] { zoom->setValue(100); });
        content->addWidget(panel(canvas, "Composition"), 3);
        auto show = new QWidget;
        auto r = column(show, 14, 14);
        show->setMinimumWidth(235);
        r->addWidget(label("Roundtable Talk", "h"));
        current->setWordWrap(true);
        r->addWidget(current);
        r->addWidget(assign);
        auto note = label("New lines use this framing. Existing edits keep their own settings.", "sub");
        note->setWordWrap(true);
        r->addWidget(note);
        r->addStretch();
        content->addWidget(panel(show, "Show Defaults"), 1);
        connect(presets, &QListWidget::currentRowChanged, this, [this](int i) {
            if (i < 0)
                return;
            preview->still = t->stills[i];
            heading->setText(t->assets[i]);
            zoom->setValue(scales.value(i, 100));
            preview->update();
            refresh();
        });
        connect(zoom, &QSlider::valueChanged, this, [this, amount](int value) {
            scales[presets->currentRow()] = value;
            amount->setText(QString::number(value) + " %");
            preview->zoom = value;
            preview->update();
            refresh();
        });
        connect(assign, &QPushButton::clicked, this, [this] {
            int i = presets->currentRow();
            t->defaults[t->assets[i].section(' ', 0, 0)] = {i, zoom->value()};
            refresh();
        });
        presets->setCurrentRow(1);
    }
    void refresh()
    {
        int i = presets->currentRow();
        if (i < 0)
            return;
        auto actor = t->assets[i].section(' ', 0, 0);
        auto d = t->defaults.value(actor);
        current->setText("Default for " + actor + "\n" + t->assets[d.image] + "   /   " + QString::number(d.scale) +
                         "%");
        bool same = d.image == i && d.scale == zoom->value();
        assign->setText(same ? "Current default" : "Set as show default");
        assign->setEnabled(!same);
    }
};
