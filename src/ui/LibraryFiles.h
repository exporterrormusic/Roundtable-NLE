#pragma once

#include <QString>
#include <QVector>

namespace rt::library {

QString identity(const QString& path);
bool sameFile(const QString& a, const QString& b);
bool validLeaf(const QString& name);

// Only root/File.rtp and root/Folder/File.rtp are managed. A file reached
// through a link or junction is a reference even when its target is local.
bool isManagedProject(const QString& root, const QString& file);
bool isLinked(const QString& path);
QString projectDigest(const QString& path);

struct ArchivedProject {
    QString id;
    QString original;
    QString digest;
    QString created;
    QString action;
};

QVector<ArchivedProject> archivedProjects(const QString& root);
// The expected digest binds a confirmation to the bytes the user reviewed.
// All operations return an empty string on success, an explanation on failure.
[[nodiscard]] QString archiveProject(const QString& root, const QString& file,
                                     const QString& expectedDigest);
[[nodiscard]] QString restoreProject(const QString& root, const ArchivedProject& entry);
[[nodiscard]] QString moveFlatProject(const QString& root, const QString& file,
                                      const QString& expectedDigest);
[[nodiscard]] QString renameProjectFile(const QString& file, const QString& newName);

} // namespace rt::library
