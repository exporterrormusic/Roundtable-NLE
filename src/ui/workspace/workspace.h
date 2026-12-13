#pragma once
#include "panels/project/ProjectPanel.h"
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
QToolButton *separateComposer(MainWindow &mw, QWidget *nav)
{
    auto group = nav->findChild<QButtonGroup *>();
    auto people = group->button(int(Page::Characters));
    auto open = mw.characterShotPanel()->findChild<QPushButton *>("ComposerAction");
    auto library = mw.characterShotPanel()->findChild<QPushButton *>("LibraryAction");
    auto shot = new QToolButton(nav);
    shot->setObjectName("ShotComposerNav");
    shot->setCheckable(true);
    shot->setToolTip("Shot Composer");
    shot->setAccessibleName(shot->toolTip());
    shot->setFixedSize(40, 46);
    shot->setCursor(Qt::PointingHandCursor);
    shot->setStyleSheet(
        "QToolButton{background:transparent;border:0;border-left:2px solid transparent;margin:5px "
        "0;}QToolButton:hover{background:#33363b;}QToolButton:checked{border-color:#72baff;background:#393d42;}");
    QPixmap icon(48, 48);
    icon.fill(Qt::transparent);
    {
        QPainter p(&icon);
        p.setRenderHint(QPainter::Antialiasing);
        p.scale(2, 2);
        p.setPen(QPen(QColor("#c3c7ce"), 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawRoundedRect(QRectF(2, 6, 20, 14), 1.5, 1.5);
        p.drawLine(2, 10, 22, 10);
        for (int x : {5, 11, 17})
            p.drawLine(x, 10, x + 3, 6);
    }
    shot->setIcon(QIcon(icon));
    shot->setIconSize(QSize(24, 24));
    static_cast<QVBoxLayout *>(nav->layout())->insertWidget(2, shot, 0, Qt::AlignHCenter);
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
    group->button(int(Page::Audio))->setToolTip("Script Sync");
    return shot;
}
class ProjectStyle : public QObject
{
    ProjectPanel *panel;
    QTableWidget *table;
    QTimer redraw;
    void styleNewPanel()
    {
        auto side = panel->findChild<QWidget *>("SidePanel");
        for (auto button : side->findChildren<QPushButton *>())
        {
            if (!button->icon().isNull())
                button->setIcon(symbol(0xe8b7));
            if (button->isCheckable() && button->parentWidget())
            {
                QString css = "QPushButton{font:600 13px 'Segoe UI';color:#dde2eb;border:1px solid "
                              "#39404b;border-radius:3px;background:#262a31;}QPushButton:hover{background:#343b45;}"
                              "QPushButton:checked{background:#314b69;color:#e0edff;border-color:#6ba7e7;}";
                if (button->styleSheet() != css)
                    button->setStyleSheet(css);
            }
        }
        for (auto l : side->findChildren<QLabel *>(QRegularExpression("^NewStepLbl")))
        {
            l->setStyleSheet("font:600 12px 'Segoe UI';color:#b8c3d1;border:none;background:transparent;");
        }
    }
    void tidyTable()
    {
        auto head = table->horizontalHeader();
        head->setFixedHeight(34);
        head->setMinimumSectionSize(60);
        table->setShowGrid(false);
        table->setStyleSheet(
            R"(QTableWidget{background:#1e2126;alternate-background-color:#22252b;selection-background-color:#354e6d;selection-color:white;border:none;outline:0;}
           QTableWidget::item{border-bottom:1px solid #30343b;padding:3px;}
           QHeaderView::section{background:#181b20;color:#a8b1c0;border:none;font:600 11px 'Segoe UI';padding:7px;})");
        for (int row = 0; row < table->rowCount(); ++row)
        {
            table->setRowHeight(row, 90);
            for (int col = 1; col < table->columnCount(); ++col)
                if (auto item = table->item(row, col))
                {
                    QFont f("Segoe UI");
                    f.setPixelSize(col == 1 ? 15 : 13);
                    if (col == 1)
                        f.setWeight(QFont::DemiBold);
                    item->setFont(f);
                }
            auto cell = table->cellWidget(row, 0);
            if (!cell)
                continue;
            if (auto image = cell->findChild<QLabel *>())
            {
                image->parentWidget()->setFixedSize(128, 72);
                image->setGeometry(0, 0, 128, 72);
                image->setScaledContents(true);
                image->setStyleSheet("background:#2e343e;font:600 13px 'Segoe UI';color:#adb6c5;");
                if (auto cam = cell->findChild<QPushButton *>())
                {
                    cam->setText("");
                    cam->setIcon(symbol(0xe722));
                    cam->setIconSize({15, 15});
                    cam->setFixedSize(24, 24);
                    cam->move(100, 44);
                }
            }
        }
        for (auto ed : panel->findChild<QWidget *>("ContentArea")->findChildren<QLineEdit *>())
        {
            ed->setFixedHeight(32);
            ed->setPlaceholderText("Search projects");
            ed->setStyleSheet("background:#181b20;border:1px solid #383e49;font:13px 'Segoe UI';padding:4px 10px;");
        }
        for (auto combo : panel->findChild<QWidget *>("ContentArea")->findChildren<QComboBox *>())
        {
            combo->setFixedSize(165, 32);
            combo->setStyleSheet("QComboBox{background:#292d34;font:13px 'Segoe UI';padding:4px 10px;}");
        }
        if (auto b = panel->findChild<QWidget *>("ContentArea")->findChild<QPushButton *>("GhostBtn"))
        {
            b->setFixedSize(32, 32);
            b->setIconSize({18, 18});
            b->setStyleSheet("QPushButton{padding:0;background:#30353d;border:0;border-radius:3px;}QPushButton:hover{"
                             "background:#434c5a;}");
        }
    }
    bool eventFilter(QObject *o, QEvent *e) override
    {
        if (o == table->viewport() && e->type() == QEvent::Resize)
        {
            auto head = table->horizontalHeader();
            QSignalBlocker block(head);
            table->setColumnWidth(1, qBound(215, table->viewport()->width() - 740, 480));
        }
        if (o->objectName() == "SidePanel" && (e->type() == QEvent::Show || e->type() == QEvent::Resize))
            QTimer::singleShot(0, this, [this] { styleNewPanel(); });
        if (o == panel && (e->type() == QEvent::Show || e->type() == QEvent::Resize))
            redraw.start();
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
        asCommands(tools);
        tools.bar->insertStretch(4);
        delete tools.bar->takeAt(tools.bar->count() - 1);
        int codes[] = {0xe710, 0xe8e5, 0xe74e, 0xe713};
        for (int i = 0; i < 4; ++i)
            tools.buttons[i]->setIcon(symbol(codes[i]));
        tools.buttons[0]->setObjectName("NewProject");
        auto content = panel->findChild<QWidget *>("ContentArea");
        table = content->findChild<QTableWidget *>("ProjectTable");
        table->viewport()->installEventFilter(this);
        panel->findChild<QWidget *>("SidePanel")->installEventFilter(this);
        for (auto b : panel->findChildren<QPushButton *>())
        {
            auto label = b->text();
            label.remove(QRegularExpression("^(?:[\\x{1F300}-\\x{1FAFF}✏✨▶]\\x{FE0F}?\\s*)"));
            if (b->toolTip().startsWith("Refresh project"))
            {
                b->setIcon(symbol(0xe72c));
                b->setObjectName("GhostBtn");
                label = "";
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
                b->setFixedHeight(32);
                b->setStyleSheet("QPushButton{border-radius:3px;background:#30353d;color:#dde3eb;font:600 12px 'Segoe "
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
        redraw.setSingleShot(true);
        redraw.setInterval(0);
        connect(&redraw, &QTimer::timeout, this, [this] { tidyTable(); });
        panel->installEventFilter(this);
        connect(table->model(), &QAbstractItemModel::rowsInserted, &redraw, [this] { redraw.start(); });
        auto head = table->horizontalHeader();
        {
            QSignalBlocker block(head);
            head->setMinimumSectionSize(60);
            int widths[] = {152, 398, 154, 100, 110};
            for (int i = 0; i < 5; ++i)
                table->setColumnWidth(i, widths[i]);
        }
        tidyTable();
    }
};
} // namespace review
