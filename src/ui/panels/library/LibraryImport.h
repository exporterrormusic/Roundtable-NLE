#pragma once

#include <QObject>
#include <QStringList>

#include <functional>

class QIODevice;
class QWidget;

namespace rt::library {

enum class Collision { Skip, Replace, KeepBoth };
enum class ImportStatus { Imported, AlreadyHere, Skipped, Failed };

struct ImportResult {
    ImportStatus status;
    QString path;  // absolute, including the chosen Keep Both suffix
    QString error;

    [[nodiscard]] bool changed() const noexcept { return status == ImportStatus::Imported; }
};

using ContinueImport = std::function<bool(qint64 copied, qint64 total)>;

/// Synchronous, no dialogs or signals. A false progress result cancels before
/// publication. Importing a file onto itself always leaves it in place.
[[nodiscard]] ImportResult importFile(const QString& source, const QString& destination,
                                      Collision collision = Collision::Skip,
                                      const ContinueImport& progress = {});

/// Reject traversal, links and junctions in a library-owned destination.
[[nodiscard]] bool safeAssetPath(const QString& root, const QString& path);

/// Move the selected entries together to a private recovery folder in root.
/// The caller asks for confirmation. Empty error means all moves succeeded.
[[nodiscard]] QString recoverableRemove(const QString& root, const QStringList& paths);

class LibraryChanges final : public QObject {
    Q_OBJECT
signals:
    void filesChanged(const QStringList& paths);
};

LibraryChanges& changes();

/// Shared interactive operations. Notify other views only about real changes.
QStringList importFiles(QWidget* parent, const QStringList& sources, const QString& directory);
bool confirmRemoval(QWidget* parent, const QString& root, const QStringList& paths);

namespace detail {
// Keep exact-length streaming independent of filesystem capacity so a
// failing device can exercise short reads/writes without filling a disk.
QString copyBytes(QIODevice& source, QIODevice& stage, qint64 total, QByteArray& digest,
                  const ContinueImport& progress = {});
} // namespace detail

} // namespace rt::library
