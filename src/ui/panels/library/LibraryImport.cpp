#include "panels/library/LibraryImport.h"
#include "LibraryFiles.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QSaveFile>
#include <QPushButton>
#include <QScopeGuard>
#include <QUuid>

#include <algorithm>
#include <filesystem>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace rt::library {
namespace {

QString token()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

bool safeDirectory(QDir dir)
{
    // QFileInfo::canonicalFilePath is empty for missing files. Check the
    // existing ancestors too, before creating any missing directories.
    for (;;) {
        const auto path = dir.absolutePath();
        const QFileInfo info(path);
        if (isLinked(path) || (info.exists() && !info.isDir())) return false;
        if (dir.isRoot()) return true;
        const QString parent = info.absolutePath();
        if (parent.isEmpty() || parent == path) return false;
        dir = QDir(parent);
    }
}

bool syncStage(QFile& file)
{
    if (!file.flush()) return false;
#ifdef _WIN32
    return ::_commit(file.handle()) == 0;
#else
    return ::fsync(file.handle()) == 0;
#endif
}

// QFile::rename may silently fall back to a copy. The complete, verified
// sibling must be published in a single step with no direct-write fallback.
bool publish(const QString& from, const QString& to, bool replace)
{
#ifdef _WIN32
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
    return ::MoveFileExW(QDir::toNativeSeparators(from).toStdWString().c_str(),
                         QDir::toNativeSeparators(to).toStdWString().c_str(), flags);
#else
    const auto src = QFile::encodeName(from);
    const auto dst = QFile::encodeName(to);
    // link fails atomically on collision. The scope guard drops the staging name.
    return replace ? ::rename(src.constData(), dst.constData()) == 0
                   : ::link(src.constData(), dst.constData()) == 0;
#endif
}

bool validImage(QFile& file, const QString& suffix)
{
    const auto format = suffix.toLower().toLatin1();
    if (!QImageReader::supportedImageFormats().contains(format)) return true;
    if (!file.seek(0)) return false;
    QImageReader reader(&file);
    // A .png entry should also be readable by PNG-only consumers.
    if (format == "png" && reader.format().toLower() != "png") return false;
    return !reader.read().isNull();
}

QString uniqueNeighbor(const QFileInfo& info)
{
    const QString suffix = info.suffix().isEmpty() ? QString() : "." + info.suffix();
    for (int n = 2; n <= 10000; ++n) {
        const auto name = info.completeBaseName() + QString(" (%1)").arg(n) + suffix;
        const QFileInfo candidate(info.absoluteDir(), name);
        if (!candidate.exists() && !isLinked(candidate.absoluteFilePath())) return candidate.absoluteFilePath();
    }
    return {};
}

} // namespace

LibraryChanges& changes()
{
    static LibraryChanges instance;
    return instance;
}

bool safeAssetPath(const QString& root, const QString& path)
{
    if (root.isEmpty() || path.isEmpty()) return false;
    const QDir base(root);
    const QFileInfo target(path);
    const auto relative = base.relativeFilePath(target.absoluteFilePath());
    if (QDir::isAbsolutePath(relative) || isLinked(path)) return false;
    for (const auto& part : relative.split('/'))
        if (!validLeaf(part)) return false;
    return safeDirectory(target.absoluteDir());
}

QString detail::copyBytes(QIODevice& source, QIODevice& stage, qint64 total,
                          QByteArray& digest, const ContinueImport& progress)
{
    if (total <= 0) return QObject::tr("The source is empty.");
    QCryptographicHash hash(QCryptographicHash::Sha256);
    QByteArray buffer(1024 * 1024, Qt::Uninitialized);
    qint64 copied = 0;
    while (copied < total) {
        const auto amount = std::min<qint64>(buffer.size(), total - copied);
        const auto n = source.read(buffer.data(), amount);
        if (n <= 0) return QObject::tr("The source could not be read completely.");
        if (stage.write(buffer.constData(), n) != n)
            return QObject::tr("Incomplete write. Check available disk space. %1").arg(stage.errorString());
        hash.addData(QByteArrayView(buffer.constData(), n));
        copied += n;
        if (progress && !progress(copied, total)) return QObject::tr("Import cancelled.");
    }
    digest = hash.result();
    return {};
}

ImportResult importFile(const QString& source, const QString& destination,
                        Collision collision, const ContinueImport& progress)
{
    const QFileInfo input(source);
    QFileInfo output(destination);
    auto fail = [&](const QString& reason) {
        return ImportResult{ImportStatus::Failed, output.absoluteFilePath(), reason};
    };
    if (!input.isFile() || !validLeaf(output.fileName()))
        return fail(QObject::tr("The source file or destination name is invalid."));
    if (output.exists() && sameFile(input.absoluteFilePath(), output.absoluteFilePath()))
        return {ImportStatus::AlreadyHere, output.absoluteFilePath(), {}};
    if (isLinked(destination) || (output.exists() && !output.isFile()) ||
        !safeDirectory(output.absoluteDir()))
        return fail(QObject::tr("Choose a regular destination without links or junctions."));
    if (output.exists()) {
        if (collision == Collision::Skip)
            return {ImportStatus::Skipped, output.absoluteFilePath(), {}};
        if (collision == Collision::KeepBoth) {
            const auto path = uniqueNeighbor(output);
            if (path.isEmpty()) return fail(QObject::tr("Could not find an unused file name."));
            output = QFileInfo(path);
        }
    }
    const bool replacing = output.exists();
    const auto previousSize = output.size();
    const auto previousTime = output.lastModified();
    if (replacing && (collision != Collision::Replace || !output.isWritable()))
        return fail(QObject::tr("The destination is occupied or read-only."));

    QFile in(input.absoluteFilePath());
    if (!in.open(QIODevice::ReadOnly)) return fail(in.errorString());
    const auto bytes = in.size();
    const auto sourceTime = input.lastModified();
    if (bytes <= 0) return fail(QObject::tr("The source is empty."));
    if (!QDir().mkpath(output.absolutePath()) || !safeDirectory(output.absoluteDir()))
        return fail(QObject::tr("Cannot create the library directory."));

    // Use a readable, exclusive sibling so we can verify the bytes on disk
    // and support no-replace publication. QSaveFile only exposes write access.
    const auto stagePath = output.absoluteDir().filePath(".rt-import-" + token() + ".part");
    QFile stage(stagePath);
    if (!stage.open(QIODevice::ReadWrite | QIODevice::NewOnly)) return fail(stage.errorString());
    const auto cleanup = qScopeGuard([&] {
        stage.close();
        if (QFileInfo::exists(stagePath) && !QFile::remove(stagePath))
            qWarning("Could not clean up a staged library import.");
    });
    QByteArray digest;
    if (const auto error = detail::copyBytes(in, stage, bytes, digest, progress); !error.isEmpty())
        return fail(error);
    if (!syncStage(stage) || stage.size() != bytes || !stage.seek(0))
        return fail(QObject::tr("Could not finish the staged file. Check available disk space."));
    QCryptographicHash verification(QCryptographicHash::Sha256);
    if (!verification.addData(&stage) || verification.result() != digest ||
        !validImage(stage, output.suffix()))
        return fail(QObject::tr("The copied bytes or image data could not be verified."));
    stage.close();
    const QFileInfo current(output.absoluteFilePath());
    if (in.size() != bytes || QFileInfo(source).lastModified() != sourceTime ||
        stage.error() != QFileDevice::NoError || isLinked(current.absoluteFilePath()) ||
        !safeDirectory(current.absoluteDir()) || current.exists() != replacing ||
        (replacing && (!current.isFile() || current.size() != previousSize ||
                       current.lastModified() != previousTime || sameFile(source, current.absoluteFilePath()))))
        return fail(QObject::tr("The source or destination changed during import."));
    if (!publish(stagePath, current.absoluteFilePath(), replacing))
        return fail(QObject::tr("Could not publish the copy. Check permissions and close applications using the file."));
    return {ImportStatus::Imported, current.absoluteFilePath(), {}};
}

QString recoverableRemove(const QString& root, const QStringList& paths)
{
    if (paths.isEmpty()) return QObject::tr("No files selected.");
    QStringList targets;
    for (const auto& path : paths) {
        const QFileInfo info(path);
        const auto first = QDir(root).relativeFilePath(info.absoluteFilePath()).section('/', 0, 0);
        if (first.compare(".recovery", Qt::CaseInsensitive) == 0 ||
            !safeAssetPath(root, path) || !info.exists())
            return QObject::tr("Missing or unsafe library entry: %1").arg(path);
        targets.append(info.absoluteFilePath());
    }
    // One private directory per operation. No recursive removal, even for
    // character folders with extra files. A failed batch rolls back in reverse.
    const QDir recovery(QDir(root).filePath(".recovery/" + token()));
    if (!safeAssetPath(root, recovery.absolutePath()) || !QDir().mkpath(recovery.absolutePath()))
        return QObject::tr("Could not create the recovery folder.");
    // A basename alone cannot identify a nested asset after an interruption.
    // Write the relative paths before moving any entries so a user can
    // restore them even when the application never finishes the batch.
    QJsonArray entries;
    for (const auto& path : targets)
        entries.append(QJsonObject{{"original", QDir(root).relativeFilePath(path)},
                                   {"stored", QFileInfo(path).fileName()}});
    const auto bytes = QJsonDocument(QJsonObject{{"version", 1}, {"files", entries}}).toJson();
    QSaveFile receipt(recovery.filePath(".roundtable-asset-receipt.json"));
    receipt.setDirectWriteFallback(false);
    if (!receipt.open(QIODevice::WriteOnly) || receipt.write(bytes) != bytes.size() || !receipt.commit())
        return QObject::tr("Could not record the original file locations. No files were moved.");
    QStringList moved;
    for (const auto& path : targets) {
        const QString dest = recovery.filePath(QFileInfo(path).fileName());
        std::error_code ec;
        if (!QFileInfo::exists(dest) && safeAssetPath(root, path))
            std::filesystem::rename(QFileInfo(path).filesystemFilePath(),
                                    QFileInfo(dest).filesystemFilePath(), ec);
        else
            ec = std::make_error_code(std::errc::file_exists);
        if (ec) {
            bool restored = true;
            for (qsizetype i = moved.size(); i-- > 0;) {
                if (QFileInfo::exists(targets[i]) || !safeAssetPath(root, targets[i])) {
                    restored = false;
                    continue;
                }
                std::filesystem::rename(QFileInfo(moved[i]).filesystemFilePath(),
                                        QFileInfo(targets[i]).filesystemFilePath(), ec);
                if (ec) restored = false;
            }
            if (!restored)
                return QObject::tr("Could not restore every file. Recover any remaining files from %1.")
                    .arg(recovery.absolutePath());
            return QObject::tr("Could not move %1 to recovery.").arg(path);
        }
        moved.append(dest);
    }
    return {};
}

QStringList importFiles(QWidget* parent, const QStringList& sources, const QString& directory)
{
    QStringList changed;
    for (const auto& source : sources) {
        const auto destination = QDir(directory).filePath(QFileInfo(source).fileName());
        auto result = importFile(source, destination);
        if (result.status == ImportStatus::Skipped) {
            QMessageBox box(QMessageBox::Question, QObject::tr("File already exists"),
                QObject::tr("A file already exists at %1.").arg(result.path), QMessageBox::Cancel, parent);
            auto* skip = box.addButton(QObject::tr("Skip"), QMessageBox::RejectRole);
            auto* keep = box.addButton(QObject::tr("Keep Both"), QMessageBox::ActionRole);
            auto* replace = box.addButton(QObject::tr("Replace"), QMessageBox::DestructiveRole);
            box.setDefaultButton(skip);
            box.exec();
            if (box.clickedButton() == skip) continue;
            if (box.clickedButton() != keep && box.clickedButton() != replace) break;
            result = importFile(source, destination,
                                box.clickedButton() == keep ? Collision::KeepBoth : Collision::Replace);
        }
        if (result.changed()) changed.append(result.path);
        if (result.status == ImportStatus::Failed)
            QMessageBox::warning(parent, QObject::tr("Import failed"),
                                 QObject::tr("%1\n%2").arg(source, result.error));
    }
    if (!changed.isEmpty()) emit changes().filesChanged(changed);
    return changed;
}

bool confirmRemoval(QWidget* parent, const QString& root, const QStringList& paths)
{
    const auto ask = QObject::tr("Move the following entries to %1?\n\n%2")
        .arg(QDir(root).absoluteFilePath(".recovery"), paths.join('\n'));
    if (QMessageBox::question(parent, QObject::tr("Move to recovery"), ask,
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return false;
    const auto error = recoverableRemove(root, paths);
    if (!error.isEmpty()) {
        QMessageBox::warning(parent, QObject::tr("Could not move to recovery"), error);
        return false;
    }
    QStringList removed;
    for (const auto& path : paths) removed << QFileInfo(path).absoluteFilePath();
    emit changes().filesChanged(removed);
    return true;
}

} // namespace rt::library
