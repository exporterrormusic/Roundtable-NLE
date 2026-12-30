// Project panel actions must keep their selected path even with duplicate names.
#include <gtest/gtest.h>

#include "Settings.h"
#include "panels/project/ProjectPanel.h"

#include <QApplication>
#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QInputDialog>
#include <QMenu>
#include <QPushButton>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>

#include <memory>

namespace {

QByteArray contents(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

class ProjectPanelTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        QStandardPaths::setTestModeEnabled(true);
        static int argc = 1;
        static char name[] = "test_project_panel";
        static char* argv[] = {name, nullptr};
        static QApplication app(argc, argv);
        settings = std::make_unique<QTemporaryDir>();
        ASSERT_TRUE(settings->isValid());
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings->path());
    }

    static void TearDownTestSuite() { settings.reset(); }

    void SetUp() override
    {
        ASSERT_TRUE(files.isValid());
        root = files.filePath("projects");
        ASSERT_TRUE(QDir().mkpath(root + "/Episode"));
        ASSERT_TRUE(QDir().mkpath(files.filePath("external")));
        managed.name = external.name = "Episode";
        managed.filePath = root + "/Episode/Episode.rtp";
        external.filePath = files.filePath("external/Episode.rtp");
        external.isExternal = true;
        for (const auto& path : {managed.filePath, external.filePath}) {
            QFile file(path);
            ASSERT_TRUE(file.open(QIODevice::WriteOnly));
            ASSERT_EQ(file.write(path.toUtf8()), path.toUtf8().size());
        }
        // The file browser reads this directory during panel construction.
        rt::appSettings().setValue("ProjectsDirectory", root);
        panel = std::make_unique<rt::ProjectPanel>();
        panel->setProjectsDirectory(root);
        table = panel->findChild<QTableWidget*>("ProjectTable");
        ASSERT_NE(table, nullptr);
    }

    int row(const QString& path) const
    {
        for (int i = 0; i < table->rowCount(); ++i)
            if (table->item(i, 1)->data(Qt::UserRole + 1).toString() == path) return i;
        return -1;
    }

    static inline std::unique_ptr<QTemporaryDir> settings;
    QTemporaryDir files;
    QString root;
    rt::ProjectInfo managed, external;
    std::unique_ptr<rt::ProjectPanel> panel;
    QTableWidget* table{};
};

TEST_F(ProjectPanelTest, RecoveryIsAvailableWithAnEmptyList)
{
    panel->setProjects({});
    auto* button = panel->findChild<QPushButton*>("RestoreProject");
    ASSERT_NE(button, nullptr);
    ASSERT_TRUE(button->isEnabled());
    QSignalSpy requests(panel.get(), &rt::ProjectPanel::restoreProjectRequested);
    button->click();
    EXPECT_EQ(requests.size(), 1);
}

TEST_F(ProjectPanelTest, SameNameActionsAndRebuildUseTheSelectedFile)
{
    panel->setProjects({managed, external});
    ASSERT_EQ(table->rowCount(), 2);
    EXPECT_TRUE(panel->projectFilePath(managed.name).isEmpty());
    panel->setCurrentProjectName(managed.name);
    for (int i = 0; i < 2; ++i)
        EXPECT_FALSE(table->item(i, 1)->text().contains("CURRENT"));
    panel->setCurrentProjectName(managed.name, managed.filePath);
    ASSERT_GE(row(managed.filePath), 0);
    ASSERT_GE(row(external.filePath), 0);
    EXPECT_TRUE(table->item(row(managed.filePath), 1)->text().contains("CURRENT"));
    EXPECT_FALSE(table->item(row(external.filePath), 1)->text().contains("CURRENT"));
    table->selectRow(row(external.filePath));
    panel->setProjects({external, managed});
    ASSERT_FALSE(table->selectedItems().isEmpty());
    EXPECT_EQ(table->selectedItems().first()->row(), row(external.filePath));

    QSignalSpy opened(panel.get(), &rt::ProjectPanel::openProject);
    QSignalSpy duplicated(panel.get(), &rt::ProjectPanel::duplicateProject);
    QSignalSpy renamed(panel.get(), &rt::ProjectPanel::renameProject);
    QSignalSpy removed(panel.get(), &rt::ProjectPanel::deleteProject);
    table->cellDoubleClicked(row(external.filePath), 1);
    for (auto* button : panel->findChildren<QPushButton*>()) {
        if (!button->isEnabled()) continue;
        if (button->text().endsWith("Duplicate") || button->text() == "Remove from List")
            button->click();
        if (button->text().endsWith("Rename")) {
            QTimer::singleShot(0, panel.get(), [this] {
                if (auto* dlg = panel->findChild<QInputDialog*>()) {
                    dlg->setTextValue("Renamed");
                    dlg->accept();
                }
            });
            button->click();
        }
    }
    for (const auto* spy : {&opened, &duplicated, &renamed, &removed}) {
        ASSERT_EQ(spy->size(), 1);
        EXPECT_EQ(spy->first().last().toString(), external.filePath);
    }
    EXPECT_EQ(contents(managed.filePath), managed.filePath.toUtf8());
    EXPECT_EQ(contents(external.filePath), external.filePath.toUtf8());
}

TEST_F(ProjectPanelTest, OnlyTheSelectedFlatProjectOffersMigration)
{
    rt::ProjectInfo flat;
    flat.filePath = root + "/Flat.rtp";
    flat.name = "Flat";
    flat.isFlat = true;
    QFile file(flat.filePath);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write("flat"), 4);
    file.close();
    panel->setProjects({managed, external, flat});
    panel->resize(1400, 900);
    panel->show();
    QApplication::processEvents();
    QSignalSpy moves(panel.get(), &rt::ProjectPanel::moveProjectToFolder);
    for (const auto& project : {managed, external, flat}) {
        const auto index = row(project.filePath);
        ASSERT_GE(index, 0);
        auto* item = table->item(index, 1);
        table->scrollToItem(item);
        const auto pos = table->visualItemRect(item).center();
        ASSERT_EQ(table->itemAt(pos), item);
        bool offered = false;
        QTimer::singleShot(0, panel.get(), [&] {
            auto* menu = panel->findChild<QMenu*>(QString{}, Qt::FindDirectChildrenOnly);
            if (!menu) return;
            for (auto* action : menu->actions()) {
                if (action->text().startsWith("Move to Project Folder")) {
                    offered = true;
                    action->trigger();
                    break;
                }
            }
            menu->close();
        });
        table->customContextMenuRequested(pos);
        EXPECT_EQ(offered, project.isFlat);
    }
    ASSERT_EQ(moves.size(), 1);
    EXPECT_EQ(moves.first().front().toString(), flat.filePath);
    EXPECT_EQ(contents(flat.filePath), "flat");
}

TEST_F(ProjectPanelTest, CaptureOwnsOnlyTaggedSidecarsAndPreservesNeighboringMedia)
{
    panel->setProjects({managed, external});
    const QString png = root + "/Episode/Episode.png";
    const QString jpg = root + "/Episode/Episode.jpg";
    const QString owned = managed.filePath + ".thumbnail.png";
    const QString unrelated = external.filePath + ".thumbnail.png";
    QImage old(16, 12, QImage::Format_ARGB32);
    old.fill(Qt::green);
    ASSERT_TRUE(old.save(png));
    ASSERT_TRUE(old.save(jpg, "PNG"));
    ASSERT_TRUE(old.save(unrelated));
    const auto pngBefore = contents(png);
    const auto jpgBefore = contents(jpg);
    const auto externalBefore = contents(unrelated);
    QImage image(32, 20, QImage::Format_ARGB32);
    image.fill(Qt::red);
    const auto capture = [&](const QString& name, const QString& file) {
        return rt::ProjectPanel::writeThumbnail(panel->thumbnailPathForProject(name, file), image);
    };
    EXPECT_FALSE(capture(managed.name, {}));
    EXPECT_FALSE(QFileInfo::exists(owned));
    EXPECT_FALSE(capture(external.name, external.filePath));
    EXPECT_EQ(contents(unrelated), externalBefore);
    EXPECT_TRUE(rt::ProjectPanel::readThumbnail(external.filePath).isNull());
    EXPECT_EQ(rt::ProjectPanel::readThumbnail(managed.filePath).pixelColor(0, 0), QColor(Qt::green));
    EXPECT_TRUE(capture(managed.name, managed.filePath));
    ASSERT_TRUE(rt::ProjectPanel::isProjectThumbnail(owned));
    EXPECT_EQ(rt::ProjectPanel::readThumbnail(managed.filePath).pixelColor(0, 0), QColor(Qt::red));
    ASSERT_TRUE(old.save(owned)); // another application replaced the sidecar
    const auto replaced = contents(owned);
    EXPECT_FALSE(capture(managed.name, managed.filePath));
    EXPECT_EQ(contents(owned), replaced);
    EXPECT_EQ(contents(png), pngBefore);
    EXPECT_EQ(contents(jpg), jpgBefore);
}

} // namespace
