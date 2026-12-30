#include <gtest/gtest.h>

#include "panels/characters/PuppetLibrary.h"
#include "panels/characters/CharacterDownload.h"
#include "panels/backgrounds/BackgroundDownloadPanel.h"
#include "panels/library/LibraryImport.h"

#include <QApplication>
#include <QBuffer>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QImage>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <filesystem>

namespace {
namespace lib = rt::library;
namespace puppets = rt::puppetlib;

class LibraryImport : public ::testing::Test {
protected:
    QTemporaryDir temporary;
    const QString previousDir = QDir::currentPath();

    void SetUp() override
    {
        static int argc = 1;
        static char name[] = "test_library_import";
        static char* argv[] = {name, nullptr};
        if (!QApplication::instance()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
            static auto* app = new QApplication(argc, argv);
            (void)app;
        }
        ASSERT_TRUE(temporary.isValid());
        ASSERT_TRUE(QDir::setCurrent(temporary.path()));
        ASSERT_TRUE(QDir().mkpath("incoming"));
        ASSERT_TRUE(QDir().mkpath("library"));
    }

    void TearDown() override
    {
        ASSERT_TRUE(QDir::setCurrent(previousDir));
        if (!temporary.isValid()) return;
        QDirIterator stages(temporary.path(), {"*.part"}, QDir::Files | QDir::Hidden,
                            QDirIterator::Subdirectories);
        EXPECT_FALSE(stages.hasNext());
    }

    static bool put(const QString& path, const QByteArray& bytes)
    {
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() && f.flush();
    }

    static QByteArray read(const QString& path)
    {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    }

    static bool png(const QString& path, Qt::GlobalColor color)
    {
        QImage image(12, 12, QImage::Format_ARGB32);
        image.fill(color);
        return image.save(path, "PNG");
    }
};

TEST_F(LibraryImport, OutfitRequiresAllStancePagesBeforeReplacingAnyFiles)
{
    QTemporaryDir stage;
    ASSERT_TRUE(stage.isValid());
    const QString target = "library/character/default";
    ASSERT_TRUE(QDir().mkpath(target));
    ASSERT_TRUE(put(target + "/model.skel", "previous"));
    ASSERT_TRUE(put(target + "/metadata.json", "local"));
    ASSERT_TRUE(put(stage.filePath("model.skel"), "new"));
    ASSERT_TRUE(put(stage.filePath("model.atlas"), "base.png\nsize: 12,12\n\nextra.png\nsize: 12,12\n"));
    ASSERT_TRUE(put(stage.filePath("metadata.json"), "repository"));
    ASSERT_TRUE(png(stage.filePath("base.png"), Qt::red));
    QStringList names{"model.skel", "model.atlas", "base.png", "metadata.json"};
    EXPECT_FALSE(rt::character_download::activate(stage, target, names));
    EXPECT_EQ(read(target + "/model.skel"), "previous");
    ASSERT_TRUE(png(stage.filePath("extra.png"), Qt::blue));
    names.append("extra.png");
    for (const auto* unsafe : {"../reach.png", "base.PNG", "aux.png", "aim/cover/nested.png"}) {
        auto invalid = names;
        invalid.append(unsafe);
        EXPECT_FALSE(rt::character_download::activate(stage, target, invalid));
    }
    ASSERT_TRUE(QDir(stage.path()).mkdir("aim"));
    ASSERT_TRUE(put(stage.filePath("aim/model.skel"), "aim"));
    names.append("aim/model.skel");
    EXPECT_FALSE(rt::character_download::activate(stage, target, names));
    EXPECT_EQ(read(target + "/model.skel"), "previous");
    names.removeLast();
    ASSERT_TRUE(rt::character_download::activate(stage, target, names));
    EXPECT_EQ(read(target + "/model.skel"), "new");
    EXPECT_EQ(read(target + "/metadata.json"), "local");
    EXPECT_TRUE(QFileInfo::exists(target + "/extra.png"));
}

TEST_F(LibraryImport, BackgroundCacheUsesSourceRevisionAndKeepsSortedOrder)
{
    ASSERT_TRUE(QDir().mkpath("assets/NikkeBKG"));
    const QString path = "assets/NikkeBKG/first.png";
    ASSERT_TRUE(png("assets/NikkeBKG/second.png", Qt::green));
    ASSERT_TRUE(png(path, Qt::red));
    auto verify = [](Qt::GlobalColor color) {
        rt::BackgroundDownloadPanel panel;
        panel.show();
        auto* grid = panel.backgroundGrid();
        ASSERT_TRUE(QTest::qWaitFor([&] { return grid->count() == 2 && !grid->item(0)->icon().isNull(); }));
        EXPECT_EQ(grid->item(0)->text(), "first.png");
        EXPECT_EQ(grid->item(1)->text(), "second.png");
        const auto thumbnail = grid->item(0)->icon().pixmap(32, 32).toImage();
        EXPECT_EQ(thumbnail.pixelColor(5, 5), QColor(color));
    };
    verify(Qt::red);
    verify(Qt::red);
    QImage replacement(35, 52, QImage::Format_ARGB32);
    replacement.fill(Qt::blue);
    ASSERT_TRUE(replacement.save(path));
    verify(Qt::blue);
}

TEST_F(LibraryImport, BackgroundPanelLoadsAsideAndMayCloseMeanwhile)
{
    ASSERT_TRUE(QDir().mkpath("assets/NikkeBKG"));
    constexpr int kPictures = 24;
    QImage picture(1200, 900, QImage::Format_RGB32);
    for (int i = 0; i < kPictures; ++i) {
        picture.fill(QColor::fromHsv(i * 15, 255, 255));
        ASSERT_TRUE(picture.save(QString("assets/NikkeBKG/%1.png").arg(i, 2, 10, QChar('0'))));
    }
    for (int i = 0; i < 5; ++i) {
        rt::BackgroundDownloadPanel panel;
        panel.show();
        EXPECT_EQ(panel.backgroundGrid()->count(), kPictures);   // listed at once
        QTest::qWait(3 * i);
    }
    rt::BackgroundDownloadPanel panel;
    int announced = 0;
    QObject::connect(&panel, &rt::BackgroundDownloadPanel::backgroundsDownloaded, [&] { ++announced; });
    panel.show();
    auto* grid = panel.backgroundGrid();
    ASSERT_TRUE(QTest::qWaitFor([&] { return announced > 0; }, 20000));
    for (int i = 0; i < kPictures; ++i) {
        const QImage icon = grid->item(i)->icon().pixmap(32, 32).toImage();
        ASSERT_FALSE(icon.isNull()) << i;
        const QColor shown = icon.pixelColor(icon.width() / 2, icon.height() / 2);
        EXPECT_NEAR(shown.hue(), i * 15, 2) << i;
    }
}

TEST_F(LibraryImport, SameImageAliasesAreNoOpsEvenWhenReplaceWasRequested)
{
    const auto path = QStringLiteral("library/背景 α.png");
    ASSERT_TRUE(png(path, Qt::red));
    const auto before = read(path);
    const auto alias = QDir().absoluteFilePath(QStringLiteral("library/./背景 α.png"));
    EXPECT_EQ(lib::importFile(alias, path, lib::Collision::Replace).status, lib::ImportStatus::AlreadyHere);
    EXPECT_EQ(lib::importFile(path, alias, lib::Collision::KeepBoth).status, lib::ImportStatus::AlreadyHere);
#ifdef _WIN32
    EXPECT_EQ(lib::importFile(path, path.toUpper(), lib::Collision::Replace).status,
              lib::ImportStatus::AlreadyHere);
#endif
    std::error_code ec;
    const auto hardlink = QStringLiteral("incoming/alias.png");
    std::filesystem::create_hard_link(QFileInfo(path).filesystemFilePath(),
                                      QFileInfo(hardlink).filesystemFilePath(), ec);
    ASSERT_FALSE(ec) << ec.message();
    EXPECT_EQ(lib::importFile(hardlink, path, lib::Collision::Replace).status,
              lib::ImportStatus::AlreadyHere);
    EXPECT_EQ(read(path), before);
    EXPECT_EQ(read(hardlink), before);
    EXPECT_EQ(QDir("library").entryList(QDir::Files).size(), 1);
}

TEST_F(LibraryImport, UnicodeSkipKeepBothAndReplacePreserveTheSource)
{
    const auto from = QStringLiteral("incoming/План.新.bin");
    const auto into = QStringLiteral("library/План.新.bin");
    const QByteArray bytes(2 * 1024 * 1024 + 41, 'v');
    ASSERT_TRUE(put(from, bytes));
    ASSERT_TRUE(put(into, "previous"));
    ASSERT_TRUE(put(QStringLiteral("library/План.新 (2).bin"), "different"));
    EXPECT_EQ(lib::importFile(from, into).status, lib::ImportStatus::Skipped);
    const auto copy = lib::importFile(from, into, lib::Collision::KeepBoth);
    ASSERT_TRUE(copy.changed()) << copy.error.toStdString();
    EXPECT_EQ(QFileInfo(copy.path).fileName(), QStringLiteral("План.新 (3).bin"));
    EXPECT_EQ(read(copy.path), bytes);
    EXPECT_EQ(read(into), "previous");
    EXPECT_EQ(read(QStringLiteral("library/План.新 (2).bin")), "different");
    const auto replaced = lib::importFile(from, into, lib::Collision::Replace);
    ASSERT_TRUE(replaced.changed()) << replaced.error.toStdString();
    EXPECT_EQ(read(into), bytes);
    EXPECT_EQ(read(from), bytes);
}

TEST_F(LibraryImport, FailedValidationAndInterruptedCopyLeaveDestinationUntouched)
{
    const QString path("library/rest.png");
    ASSERT_TRUE(png(path, Qt::blue));
    const auto before = read(path);
    ASSERT_TRUE(put("incoming/broken.png", "not an image"));
    ASSERT_TRUE(put("incoming/empty.png", {}));
    for (const auto& name : {"missing.png", "broken.png", "empty.png"}) {
        auto result = lib::importFile("incoming/" + QString(name), path, lib::Collision::Replace);
        EXPECT_EQ(result.status, lib::ImportStatus::Failed);
        EXPECT_FALSE(result.error.isEmpty());
        EXPECT_EQ(read(path), before);
    }
    const QByteArray bytes(2 * 1024 * 1024, 'a');
    ASSERT_TRUE(put("incoming/large.bin", bytes));
    bool cancelled = false;
    auto result = lib::importFile("incoming/large.bin", path, lib::Collision::Replace,
        [&](qint64 copied, qint64 total) {
            cancelled = copied > 0 && copied < total;
            EXPECT_EQ(read(path), before);
            return false;
        });
    EXPECT_TRUE(cancelled);
    EXPECT_EQ(result.status, lib::ImportStatus::Failed);
    EXPECT_EQ(read(path), before);
    EXPECT_EQ(read("incoming/large.bin"), bytes);
}

TEST_F(LibraryImport, LateCollisionCannotClobberAFileCreatedDuringTheCopy)
{
    ASSERT_TRUE(put("incoming/a", "new bytes"));
    const auto result = lib::importFile("incoming/a", "library/a", lib::Collision::Skip,
        [](qint64, qint64) { return put("library/a", "independent writer"); });
    EXPECT_EQ(result.status, lib::ImportStatus::Failed);
    EXPECT_EQ(read("library/a"), "independent writer");
}

TEST_F(LibraryImport, SimulatedDiskFullAndPrematureEofAreErrors)
{
    class FullDisk final : public QIODevice {
        qint64 readData(char*, qint64) override { return -1; }
        qint64 writeData(const char*, qint64 length) override {
            setErrorString("disk full");
            return length - 1;
        }
    } disk;
    ASSERT_TRUE(disk.open(QIODevice::WriteOnly | QIODevice::Unbuffered));
    QByteArray bytes("abcdefghijklmnopqrstuvwxyz");
    QBuffer input(&bytes), output;
    ASSERT_TRUE(input.open(QIODevice::ReadOnly));
    ASSERT_TRUE(output.open(QIODevice::WriteOnly));
    QByteArray digest;
    EXPECT_FALSE(lib::detail::copyBytes(input, disk, bytes.size(), digest).isEmpty());
    EXPECT_TRUE(digest.isEmpty());
    ASSERT_TRUE(input.seek(0));
    EXPECT_FALSE(lib::detail::copyBytes(input, output, bytes.size() + 1, digest).isEmpty());
    EXPECT_TRUE(digest.isEmpty());
}

TEST_F(LibraryImport, BatchOnlyNotifiesForPublishedPaths)
{
    ASSERT_TRUE(png("incoming/new.png", Qt::green));
    ASSERT_TRUE(png("library/here.png", Qt::blue));
    QSignalSpy changes(&lib::changes(), &lib::LibraryChanges::filesChanged);
    const auto added = lib::importFiles(nullptr, {"library/here.png", "incoming/new.png"}, "library");
    ASSERT_EQ(changes.size(), 1);
    EXPECT_EQ(added, QStringList{QFileInfo("library/new.png").absoluteFilePath()});
    EXPECT_EQ(changes.first().first().toStringList(), added);
    EXPECT_TRUE(lib::importFiles(nullptr, added, "library").isEmpty());
    EXPECT_EQ(changes.size(), 1);
    EXPECT_EQ(read("library/new.png"), read("incoming/new.png"));
}

TEST_F(LibraryImport, RecoveryIsScopedAndMovesEntireFoldersWithoutDeletingExtras)
{
    ASSERT_TRUE(put("incoming/external", "external"));
    ASSERT_TRUE(QDir().mkpath("library/actor"));
    ASSERT_TRUE(put("library/actor/extra", "keep"));
    EXPECT_FALSE(lib::recoverableRemove("library", {"library"}).isEmpty());
    EXPECT_FALSE(lib::recoverableRemove("library", {"library/actor", "incoming/external"}).isEmpty());
    EXPECT_FALSE(lib::recoverableRemove("library", {"library/actor", "library/missing"}).isEmpty());
    EXPECT_EQ(read("incoming/external"), "external");
    EXPECT_EQ(read("library/actor/extra"), "keep");
    const auto error = lib::recoverableRemove("library", {"library/actor"});
    ASSERT_TRUE(error.isEmpty()) << error.toStdString();
    EXPECT_FALSE(QFileInfo::exists("library/actor"));
    QDirIterator entries("library/.recovery", {"extra"}, QDir::Files, QDirIterator::Subdirectories);
    ASSERT_TRUE(entries.hasNext());
    const auto recovered = entries.next();
    EXPECT_EQ(read(recovered), "keep");
    QDir storage = QFileInfo(recovered).absoluteDir();
    ASSERT_TRUE(storage.cdUp());
    const auto receipt = read(storage.filePath(".roundtable-asset-receipt.json"));
    EXPECT_TRUE(receipt.contains("\"original\": \"actor\""));
    EXPECT_FALSE(lib::recoverableRemove("library", {recovered}).isEmpty());
    EXPECT_EQ(read(recovered), "keep");
}

TEST_F(LibraryImport, PartialRecoveryFailureRestoresEarlierEntries)
{
    ASSERT_TRUE(QDir().mkpath("library/sub"));
    ASSERT_TRUE(put("library/file", "root"));
    ASSERT_TRUE(put("library/sub/file", "sub"));
    EXPECT_FALSE(lib::recoverableRemove("library", {"library/file", "library/sub/file"}).isEmpty());
    EXPECT_EQ(read("library/file"), "root");
    EXPECT_EQ(read("library/sub/file"), "sub");
}

TEST_F(LibraryImport, PuppetFaceSelectionAndFailedManifestKeepExistingPixels)
{
    ASSERT_TRUE(png("incoming/rest.png", Qt::red));
    ASSERT_TRUE(png("incoming/next.png", Qt::green));
    const QString folder = QStringLiteral("演者");
    const QString key("Default/Idle");
    auto original = puppets::importFaceImage(folder, key, 0, "incoming/rest.png");
    ASSERT_FALSE(original.isEmpty());
    EXPECT_TRUE(QDir::isRelativePath(original));
    rt::PuppetManifest manifest;
    manifest.folderName = folder;
    manifest.variantOrder << key;
    manifest.variants[key].faces[0] = original;
    ASSERT_TRUE(puppets::save(manifest));
    const auto previous = read(puppets::manifestPath(folder));
    const auto before = read(original);
    const auto existing = puppets::importFaceImage(folder, key, 0, QFileInfo(original).absoluteFilePath());
    EXPECT_EQ(existing, original);
    auto replacement = puppets::importFaceImage(folder, key, 0, "incoming/next.png");
    ASSERT_FALSE(replacement.isEmpty());
    EXPECT_NE(replacement, original);
    EXPECT_EQ(read(replacement), read("incoming/next.png"));
    manifest.variants[key].faces[0] = replacement;
    manifest.variantOrder << "../escape";
    EXPECT_FALSE(puppets::save(manifest));
    EXPECT_EQ(read(puppets::manifestPath(folder)), previous);
    EXPECT_EQ(read(original), before);
    EXPECT_TRUE(puppets::importFaceImage(folder, "../../reach", 1, "incoming/rest.png").isEmpty());
    EXPECT_TRUE(puppets::importFaceImage("..", "Idle", 1, "incoming/rest.png").isEmpty());
    EXPECT_FALSE(puppets::remove(".."));
}

TEST_F(LibraryImport, RemovingARenamedVariantRetainsImagesSharedByItsSibling)
{
    ASSERT_TRUE(png("incoming/rest.png", Qt::blue));
    const auto path = puppets::importFaceImage("Actor", "Coat/Idle", 0, "incoming/rest.png");
    ASSERT_FALSE(path.isEmpty());
    rt::PuppetManifest m;
    m.folderName = "Actor";
    m.variantOrder << "Coat/Idle" << "Coat/Wave";
    m.variants["Coat/Idle"].faces[0] = path;
    m.variants["Coat/Wave"].faces[0] = path;
    ASSERT_TRUE(puppets::save(m));
    ASSERT_TRUE(puppets::renameVariantKey("Actor", "Coat/Idle", "Suit/Idle"));
    ASSERT_TRUE(puppets::removeVariant("Actor", "Suit/Idle"));
    ASSERT_TRUE(puppets::load("Actor", m));
    EXPECT_EQ(m.variantOrder, QStringList{"Coat/Wave"});
    EXPECT_EQ(read(path), read("incoming/rest.png"));
    ASSERT_TRUE(puppets::removeVariant("Actor", "Coat/Wave"));
    EXPECT_FALSE(QFileInfo::exists(puppets::manifestPath("Actor")));
    ASSERT_TRUE(put(puppets::manifestPath(".recovery"), "not a library entry"));
    EXPECT_TRUE(puppets::listPuppetFolders().isEmpty());
}

} // namespace
