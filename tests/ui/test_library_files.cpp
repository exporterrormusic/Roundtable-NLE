#include <gtest/gtest.h>
#include "LibraryFiles.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

using namespace rt::library;

namespace {
class ProjectLibraryFiles : public ::testing::Test {
protected:
    QTemporaryDir files;
    QString root;
    QString file;
    void SetUp() override
    {
        ASSERT_TRUE(files.isValid());
        root = files.filePath("projects");
        ASSERT_TRUE(QDir().mkpath(root));
        file = root + QStringLiteral("/\u6771\u4eac.rtp");
        write(file, "important");
    }
    static void write(const QString& path, const QByteArray& data)
    {
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(data), data.size());
    }
    static QByteArray bytes(const QString& path)
    {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    }
};

TEST_F(ProjectLibraryFiles, OutsidePathsAndNameAliasesFailClosed)
{
    EXPECT_TRUE(isManagedProject(root, file));
    EXPECT_TRUE(isManagedProject(root, root + "/one/two.rtp"));
    for (const QString& path : {root + "2/one.rtp", root + "/one/a/b.rtp",
                                root + "/../film.rtp", root + "/film.rtp.bak",
                                root + "/.roundtable-recovery/a.rtp", root + "/NUL.rtp"})
        EXPECT_FALSE(isManagedProject(root, path)) << path.toStdString();
    for (const QString name : {"..", "movie.", "prn.json", "COM1", "x:y", "x\\y", "/tmp", " . "})
        EXPECT_FALSE(validLeaf(name));
    EXPECT_TRUE(validLeaf(QStringLiteral("Cut #2 \u6771\u4eac")));
    EXPECT_FALSE(sameFile({}, {}));
    EXPECT_FALSE(renameProjectFile(file, "../other").isEmpty());
    EXPECT_EQ(bytes(file), "important");
}

TEST_F(ProjectLibraryFiles, NeverReplacesARaceWinnerOrRestoresChangedBytes)
{
    const auto digest = projectDigest(file);
    write(file, "different");
    EXPECT_FALSE(archiveProject(root, file, digest).isEmpty());
    EXPECT_EQ(bytes(file), "different");
    ASSERT_TRUE(archiveProject(root, file, projectDigest(file)).isEmpty());
    ASSERT_FALSE(QFile::exists(file));
    const auto entries = archivedProjects(root);
    ASSERT_EQ(entries.size(), 1);
    const auto& entry = entries.first();
    EXPECT_EQ(entry.original, file);
    write(file, "new");
    EXPECT_FALSE(restoreProject(root, entry).isEmpty());
    EXPECT_EQ(bytes(file), "new");
    ASSERT_TRUE(QFile::rename(file, root + "/new.rtp"));
    const auto saved = root + "/.roundtable-recovery/" + entry.id + "/project.rtp.removed";
    EXPECT_EQ(bytes(saved), "different");
    write(saved, "tampered");
    EXPECT_FALSE(restoreProject(root, entry).isEmpty());
    EXPECT_FALSE(QFile::exists(file));
    EXPECT_EQ(bytes(saved), "tampered");
    write(saved, "different");
    EXPECT_TRUE(restoreProject(root, entry).isEmpty());
    EXPECT_EQ(bytes(file), "different");
    EXPECT_TRUE(archivedProjects(root).isEmpty());
}

TEST_F(ProjectLibraryFiles, ManifestCannotRedirectRestoreOutsideTheLibrary)
{
    ASSERT_TRUE(archiveProject(root, file, projectDigest(file)).isEmpty());
    const auto entries = archivedProjects(root);
    ASSERT_EQ(entries.size(), 1);
    const QString dir = root + "/.roundtable-recovery/" + entries.first().id;
    auto obj = QJsonDocument::fromJson(bytes(dir + "/manifest.json")).object();
    obj["original"] = "../escape.rtp";
    write(dir + "/manifest.json", QJsonDocument(obj).toJson());
    EXPECT_TRUE(archivedProjects(root).isEmpty());
    EXPECT_FALSE(restoreProject(root, entries.first()).isEmpty());
    EXPECT_FALSE(QFile::exists(files.filePath("escape.rtp")));
    EXPECT_EQ(bytes(dir + "/project.rtp.removed"), "important");
}

TEST_F(ProjectLibraryFiles, ExplicitMigrationPreservesBackupAndSeparatesRecoveryCopy)
{
    write(file + ".bak", "old");
    const auto digest = projectDigest(file);
    const auto moved = root + QStringLiteral("/\u6771\u4eac/\u6771\u4eac.rtp");
    const auto error = moveFlatProject(root, file, digest);
    ASSERT_TRUE(error.isEmpty()) << error.toStdString();
    EXPECT_EQ(projectDigest(moved), digest);
    EXPECT_EQ(bytes(file + ".bak"), "old");
    EXPECT_FALSE(QFile::exists(file));
    const auto entries = archivedProjects(root);
    ASSERT_EQ(entries.size(), 1);
    write(moved, "later edit");
    ASSERT_TRUE(restoreProject(root, entries.first()).isEmpty());
    EXPECT_EQ(bytes(file), "important");
    EXPECT_FALSE(moveFlatProject(root, file, digest).isEmpty());
    EXPECT_EQ(bytes(moved), "later edit");
    EXPECT_EQ(bytes(file), "important");
}

TEST_F(ProjectLibraryFiles, BlockedRecoveryAfterStagingLeavesNoSecondProject)
{
    write(root + "/.roundtable-recovery", "unrelated");
    EXPECT_FALSE(moveFlatProject(root, file, projectDigest(file)).isEmpty());
    EXPECT_EQ(bytes(file), "important");
    EXPECT_EQ(bytes(root + "/.roundtable-recovery"), "unrelated");
    EXPECT_FALSE(QDir(root + QStringLiteral("/\u6771\u4eac")).exists());
    EXPECT_TRUE(archivedProjects(root).isEmpty());
}
} // namespace
