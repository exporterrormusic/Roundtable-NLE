#pragma once
#include "panels/project/ProjectPanel.h"
#include "widgets/NavRail.h"
#include "studioReview.h"
namespace review
{
QIcon symbol(int code)
{
    QPixmap icon(40, 40);
    icon.fill(Qt::transparent);
    QPainter painter(&icon);
    QFont font("Segoe MDL2 Assets");
    font.setPixelSize(31);
    painter.setFont(font);
    painter.setPen(QColor("#c9d0da"));
    painter.drawText(icon.rect(), Qt::AlignCenter, QString(QChar(code)));
    return QIcon(icon);
}
QToolButton *separateComposer(MainWindow &mw, NavRail *nav)
{
    auto group = nav->findChild<QButtonGroup *>();
    auto people = group->button(int(Page::Characters));
    auto open = mw.characterShotPanel()->findChild<QPushButton *>("ComposerAction");
    auto library = mw.characterShotPanel()->findChild<QPushButton *>("LibraryAction");
    // Third from the top, under Characters.
    auto shot = nav->addPage(NavRail::Icon::ShotComposer, "Shot Composer", QColor(60, 205, 225), 2);
    shot->setObjectName("ShotComposerNav");
    auto mark = [=](bool active) {
        shot->setChecked(active);
        if (active)
        {
            group->setExclusive(false);
            people->setChecked(false);
            group->setExclusive(true);
        }
    };
    QObject::connect(&mw, &MainWindow::pageChanged, shot, [=](int idx) {
        mark(false);
        if (idx == int(Page::Characters) && open->isChecked() && !shot->property("opening").toBool())
        {
            auto previous = library->property("previous").value<QPushButton *>();
            (previous ? previous : library)->click();
        }
    });
    QObject::connect(shot, &QToolButton::clicked, &mw, [=, &mw] {
        if (!open->isChecked())
            library->setProperty("previous",
                                 QVariant::fromValue(qobject_cast<QPushButton *>(library->group()->checkedButton())));
        shot->setProperty("opening", true);
        mw.setCurrentPage(Page::Characters);
        shot->setProperty("opening", false);
        if (!open->isChecked())
            open->click();
        mark(true);
    });
    return shot;
}
class ProjectStyle : public QObject
{
    ProjectPanel *panel;
    QTableWidget *table;
    void styleNewPanel()
    {
        auto side = panel->findChild<QWidget *>("SidePanel");
        for (auto button : side->findChildren<QPushButton *>())
        {
            if (!button->icon().isNull())
                button->setIcon(symbol(0xe8b7));
            if (button->isCheckable() && button->parentWidget())
            {
                QString css = "QPushButton{font:600 14px 'Segoe UI';color:#dde2eb;border:1px solid "
                              "#39404b;border-radius:3px;background:#262a31;}QPushButton:hover{background:#343b45;}"
                              "QPushButton:checked{background:#314b69;color:#e0edff;border-color:#6ba7e7;}";
                if (button->styleSheet() != css)
                    button->setStyleSheet(css);
            }
        }
        for (auto l : side->findChildren<QLabel *>(QRegularExpression("^NewStepLbl")))
        {
            l->setStyleSheet("font:600 13px 'Segoe UI';color:#b8c3d1;border:none;background:transparent;");
        }
    }
    bool eventFilter(QObject *o, QEvent *e) override
    {
        if (o->objectName() == "SidePanel" && (e->type() == QEvent::Show || e->type() == QEvent::Resize))
            QTimer::singleShot(0, this, [this] { styleNewPanel(); });
        if (e->type() == QEvent::Paint || e->type() == QEvent::Show)
        {
            if (auto l = qobject_cast<QLabel *>(o))
            {
                if (l->text().startsWith("📄"))
                    l->setText(l->text().mid(4));
            }
        }
        return false;
    }

  public:
    explicit ProjectStyle(MainWindow &mw) : QObject(mw.projectPanel()), panel(mw.projectPanel())
    {
        Toolbar tools(panel, "IconRail", "Projects", {"New project", "Open…", "Save", "Settings"});
        asCommands(tools, 17);
        tools.header->setFixedHeight(66);
        tools.header->findChild<QLabel *>()->setStyleSheet(
            "color:#eff2f7;font:600 23px 'Segoe UI';padding-right:24px;background:transparent;");
        tools.bar->insertStretch(4);
        delete tools.bar->takeAt(tools.bar->count() - 1);
        int codes[] = {0xe710, 0xe8e5, 0xe74e, 0xe713};
        for (int i = 0; i < 4; ++i)
        {
            tools.buttons[i]->setIcon(symbol(codes[i]));
            tools.buttons[i]->setIconSize({25, 25});
            tools.buttons[i]->setFixedHeight(44);
        }
        tools.buttons[0]->setObjectName("NewProject");
        auto sizeLabel = new QLabel(tr("List size"));
        sizeLabel->setStyleSheet("font:16px 'Segoe UI';background:transparent;color:#cad1dc;");
        auto zoom = new QComboBox;
        zoom->setObjectName("ProjectListZoom");
        zoom->setAccessibleName(sizeLabel->text());
        zoom->setToolTip(tr("Change project thumbnails, text and row height"));
        zoom->setStyleSheet("QComboBox{font:600 17px 'Segoe UI';background:#292d34;color:#edf2fa;"
                            "border:1px solid #454d59;border-radius:3px;padding:0 10px;}"
                            "QComboBox:hover{border-color:#7196c1;}");
        zoom->setFixedSize(112, 44);
        for (int percent : {100, 125, 150, 175, 200})
            zoom->addItem(QString::number(percent) + "%", percent);
        zoom->setCurrentIndex(zoom->findData(panel->projectZoom()));
        connect(zoom, &QComboBox::currentIndexChanged, this, [this, zoom] {
            panel->setProjectZoom(zoom->currentData().toInt());
        });
        tools.bar->insertWidget(5, sizeLabel);
        tools.bar->insertWidget(6, zoom);
        tools.bar->insertSpacing(7, 12);
        auto content = panel->findChild<QWidget *>("ContentArea");
        table = content->findChild<QTableWidget *>("ProjectTable");
        panel->findChild<QWidget *>("SidePanel")->installEventFilter(this);
        for (auto b : panel->findChildren<QPushButton *>())
        {
            if (table->isAncestorOf(b))
                continue;
            auto label = b->text();
            label.remove(QRegularExpression("^(?:[\\x{1F300}-\\x{1FAFF}✏✨▶]\\x{FE0F}?\\s*)"));
            if (b->toolTip().startsWith("Refresh project"))
            {
                b->setIcon(symbol(0xe72c));
                b->setObjectName("GhostBtn");
                b->setText("");
                continue;
            }
            b->setText(label);
            if (label == "Duplicate")
            {
                auto actions = b->parentWidget();
                actions->hide();
                connect(table, &QTableWidget::itemSelectionChanged, this,
                        [this, actions] { actions->setVisible(!table->selectedItems().isEmpty()); });
            }
            if (content->isAncestorOf(b))
            {
                b->setFixedHeight(46);
                b->setStyleSheet("QPushButton{border-radius:3px;background:#30353d;color:#dde3eb;font:600 17px 'Segoe "
                                 "UI';padding:4px 11px;}QPushButton:hover{background:#434c5a;}");
            }
        }
        for (auto l : panel->findChildren<QLabel *>())
        {
            if (l->text() == "🎬" || l->text() == "📐" || l->text().startsWith("🎞"))
                l->hide();
            if (l->text().contains("No projects yet"))
                l->setText("No projects yet. Choose New project to begin.");
            if (l->objectName() == "NewSummaryName")
                l->installEventFilter(this);
        }
    }
};
} // namespace review
