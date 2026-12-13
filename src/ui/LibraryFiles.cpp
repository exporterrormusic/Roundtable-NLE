#include "LibraryFiles.h"
#include "panels/library/LibraryImport.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCoreApplication>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUuid>
#include <filesystem>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace rt::library {
namespace {
const QString recoveryName = QStringLiteral(".roundtable-recovery");

QString tr(const char* message)
{
    return QCoreApplication::translate("LibraryFiles", message);
}

QString uuid()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

// Never use a copy/delete fallback on a locked file or replace a race winner.
bool moveExclusive(const QString& from, const QString& to)
{
    if (QFileInfo::exists(to) || isLinked(to)) return false;
#ifdef Q_OS_WIN
    return MoveFileExW(QDir::toNativeSeparators(from).toStdWString().c_str(),
                       QDir::toNativeSeparators(to).toStdWString().c_str(),
                       MOVEFILE_WRITE_THROUGH) != 0;
#else
    return QFile::rename(from, to);
#endif
}

QString recoveryPath(const QString& root)
{
    return QDir(root).absoluteFilePath(recoveryName);
}

QString archivePath(const QString& root, const QString& id)
{
    return QDir(recoveryPath(root)).filePath(id);
}

QString payload(const QString& folder)
{
    return folder + "/project.rtp.removed";
}

ArchivedProject readManifest(const QString& root, const QString& id)
{
    const QString folder = archivePath(root, id);
    if (QUuid(id).isNull() || QUuid(id).toString(QUuid::WithoutBraces) != id ||
        isLinked(recoveryPath(root)) || isLinked(folder) || isLinked(payload(folder)) ||
        !QFileInfo(payload(folder)).isFile()) return {};
    QFile manifest(folder + "/manifest.json");
    if (isLinked(manifest.fileName()) || !manifest.open(QIODevice::ReadOnly) ||
        manifest.size() > 65536) return {};
    const auto obj = QJsonDocument::fromJson(manifest.readAll()).object();
    if (obj["version"].toInt() != 1 || obj["id"].toString() != id) return {};
    const QString relative = obj["original"].toString();
    const auto parts = relative.split('/');
    if (parts.size() > 2) return {};
    for (const auto& part : parts)
        if (!validLeaf(part)) return {};
    const QString path = QDir(root).absoluteFilePath(relative);
    if (!isManagedProject(root, path)) return {};
    return {id, path, obj["sha256"].toString(), obj["created"].toString(), obj["action"].toString()};
}

QString archive(const QString& root, const QString& path, const QString& expected,
                const QString& action, ArchivedProject& result)
{
    if (!isManagedProject(root, path) || expected.isEmpty() || projectDigest(path) != expected)
        return tr("The project changed or is no longer available. Refresh and try again.");
    const QString storage = recoveryPath(root);
    const QString id = uuid();
    const QString folder = archivePath(root, id);
    if (isLinked(storage) || !QDir().mkpath(storage) || isLinked(storage) ||
        !QDir(storage).mkdir(id) || isLinked(folder))
        return tr("Could not create a recovery folder in %1.").arg(storage);

    const QString created = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    // Commit ownership information first. A process exit at any later point
    // leaves the original at its old path or a discoverable recovery entry.
    const QJsonObject data{{"version", 1}, {"id", id}, {"created", created},
                           {"action", action}, {"sha256", expected},
                           {"original", QDir(root).relativeFilePath(path)}};
    const auto bytes = QJsonDocument(data).toJson();
    QSaveFile manifest(folder + "/manifest.json");
    manifest.setDirectWriteFallback(false);
    if (!manifest.open(QIODevice::WriteOnly) || manifest.write(bytes) != bytes.size() ||
        !manifest.commit())
        return tr("Could not save recovery details in %1. The original is unchanged.").arg(folder);
    if (!isManagedProject(root, path) || !moveExclusive(path, payload(folder)))
        return tr("Could not move %1 to recovery. Check permissions and open files.").arg(path);
    result = readManifest(root, id);
    if (result.id.isEmpty() || result.digest != expected || projectDigest(payload(folder)) != expected) {
        if (!moveExclusive(payload(folder), path))
            return tr("Recovery verification failed. Check the original in %1.").arg(folder);
        return tr("Recovery verification failed. The original was returned to its folder.");
    }
    return {};
}
} // namespace

QString identity(const QString& path)
{
    if (path.isEmpty()) return {};
    const QFileInfo info(path);
    QString key = info.canonicalFilePath();
    if (key.isEmpty()) key = QDir::cleanPath(info.absoluteFilePath());
#ifdef Q_OS_WIN
    key = key.toCaseFolded();
#endif
    return key;
}

bool sameFile(const QString& a, const QString& b)
{
    if (a.isEmpty() || b.isEmpty()) return false;
    if (identity(a) == identity(b)) return true;
    std::error_code ec;
    return std::filesystem::equivalent(QFileInfo(a).filesystemFilePath(),
                                       QFileInfo(b).filesystemFilePath(), ec);
}

bool validLeaf(const QString& name)
{
    static const QRegularExpression reserved(
        QStringLiteral("^(?:con|prn|aux|nul|conin\\$|conout\\$|(?:com|lpt)[0-9\u00b9\u00b2\u00b3])$"),
        QRegularExpression::CaseInsensitiveOption);
    if (name.isEmpty() || name.trimmed() != name || name.endsWith('.') ||
        reserved.match(name.section('.', 0, 0).trimmed()).hasMatch()) return false;
    for (const auto c : name)
        if (c.unicode() < 32 || QStringLiteral("\\/:*?\"<>|").contains(c)) return false;
    return true;
}

bool isLinked(const QString& path)
{
    const QFileInfo info(path);
    return info.isSymLink() || info.isJunction();
}

bool isManagedProject(const QString& root, const QString& file)
{
    if (root.isEmpty() || file.isEmpty() || !QDir::isAbsolutePath(file) || isLinked(root)) return false;
    const QFileInfo fi(file);
    if (!fi.fileName().endsWith(".rtp", Qt::CaseInsensitive) ||
        !validLeaf(fi.completeBaseName()) || isLinked(file) ||
        (fi.exists() && !fi.isFile())) return false;
    const auto parts = QDir(root).relativeFilePath(fi.absoluteFilePath()).split('/');
    if (parts.size() > 2 || parts.last() != fi.fileName() ||
        !safeAssetPath(root, file)) return false;
    if (parts.size() == 2 &&
        (!validLeaf(parts.first()) || parts.first().compare(recoveryName, Qt::CaseInsensitive) == 0 ||
         isLinked(fi.absolutePath()))) return false;
    return true;
}

QString projectDigest(const QString& path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file) ||
        file.error() != QFile::NoError || file.pos() != file.size()) return {};
    return QString::fromLatin1(hash.result().toHex());
}

QVector<ArchivedProject> archivedProjects(const QString& root)
{
    QVector<ArchivedProject> entries;
    QDir storage(recoveryPath(root));
    if (isLinked(storage.absolutePath())) return entries;
    for (const auto& id : storage.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Time)) {
        const auto entry = readManifest(root, id);
        if (!entry.id.isEmpty()) entries.append(entry);
    }
    return entries;
}

QString archiveProject(const QString& root, const QString& file, const QString& expectedDigest)
{
    ArchivedProject receipt;
    return archive(root, file, expectedDigest, "remove", receipt);
}

QString restoreProject(const QString& root, const ArchivedProject& entry)
{
    const auto stored = readManifest(root, entry.id);
    if (stored.id.isEmpty() || stored.original != entry.original || stored.digest.isEmpty() ||
        stored.digest != entry.digest)
        return tr("Recovery details changed or the destination is unsafe. Check %1.").arg(recoveryPath(root));
    const QString folder = archivePath(root, entry.id);
    if (projectDigest(payload(folder)) != stored.digest)
        return tr("The recovery copy failed its checksum. It remains in %1.").arg(folder);
    if (QFileInfo::exists(stored.original) || !QDir().mkpath(QFileInfo(stored.original).absolutePath()) ||
        !isManagedProject(root, stored.original) || !moveExclusive(payload(folder), stored.original))
        return tr("Could not restore to %1. Choose a free location by moving any conflicting file first.")
            .arg(stored.original);
    // Keep the receipt as an audit record. Only folders with a payload are listed.
    return {};
}

QString moveFlatProject(const QString& root, const QString& file, const QString& expectedDigest)
{
    const QFileInfo source(file);
    const QString dir = QDir(root).absoluteFilePath(source.completeBaseName());
    const QString destination = QDir(dir).filePath(source.fileName());
    if (!isManagedProject(root, file) || identity(root) != identity(source.absolutePath()) ||
        !isManagedProject(root, destination) || expectedDigest.isEmpty() ||
        projectDigest(file) != expectedDigest || !QDir(root).mkdir(source.completeBaseName()))
        return tr("The source changed or the destination folder is unavailable. No files were moved.");
    const QString staged = destination + ".stage-" + uuid();
    const auto copy = importFile(file, staged, Collision::Skip);
    QString error;
    ArchivedProject receipt;
    if (!copy.changed() || projectDigest(staged) != expectedDigest)
        error = copy.error.isEmpty() ? tr("Could not verify the staged project.") : copy.error;
    else
        error = archive(root, file, expectedDigest, "move", receipt);
    if (error.isEmpty()) {
        if (isManagedProject(root, destination) && moveExclusive(staged, destination)) return {};
        error = tr("Could not publish %1.").arg(destination);
        const QString rollback = restoreProject(root, receipt);
        if (!rollback.isEmpty()) error += "\n" + rollback;
    }
    if (copy.changed() && (projectDigest(staged) != expectedDigest || !QFile::remove(staged)))
        error += "\n" + tr("Check the staging file at %1.").arg(staged);
    QDir(root).rmdir(source.completeBaseName()); // Empty only. Never touch unexpected contents.
    return error;
}

QString renameProjectFile(const QString& file, const QString& newName)
{
    const QFileInfo source(file);
    if (!validLeaf(newName) || !source.isFile() || isLinked(file) || isLinked(source.absolutePath()) ||
        source.suffix().compare("rtp", Qt::CaseInsensitive) != 0)
        return tr("Choose a valid name and an ordinary project file.");
    const QString destination = source.absoluteDir().filePath(newName + "." + source.suffix());
    if (source.absoluteFilePath() == destination) return {};
#ifdef Q_OS_WIN
    // A single native rename can change case. Never route via a predictable
    // temporary name or request replacement of an existing destination.
    if (source.fileName().compare(QFileInfo(destination).fileName(), Qt::CaseInsensitive) == 0 &&
        MoveFileExW(QDir::toNativeSeparators(file).toStdWString().c_str(),
                    QDir::toNativeSeparators(destination).toStdWString().c_str(),
                    MOVEFILE_WRITE_THROUGH)) return {};
#endif
    if (!moveExclusive(file, destination))
        return tr("Could not rename the project. Check for a conflicting file or a locked project at %1.")
            .arg(destination);
    return {};
}

} // namespace rt::library
