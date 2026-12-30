/*
 * LibraryThumbnails — the pictures of a library list, read in the background.
 *
 * Library folders hold 4K pictures and videos. Reading them all while the
 * window waits froze it for seconds, and keeping them took hundreds of MB.
 */

#pragma once

#include "MediaTaskQueue.h"

#include <QHash>
#include <QIcon>
#include <QImage>
#include <QList>
#include <QObject>
#include <QPersistentModelIndex>
#include <QPixmap>
#include <QString>

class QListWidget;
class QListWidgetItem;

namespace rt {

class LibraryThumbnails : public QObject
{
public:
    /// Longest side of a thumbnail: the largest size the library lists show.
    static constexpr int kSide = 280;

    /// Reads a file's picture, of any size, on a worker thread.
    using Reader = QImage (*)(const QString& file);
    /// A picture file, already made small while it is read.
    static QImage readPicture(const QString& file);

    explicit LibraryThumbnails(QObject* parent = nullptr);
    ~LibraryThumbnails() override;

    /// Show `file` on an item that is in its list: at once when it is known,
    /// else as soon as it has been read.
    void show(QListWidgetItem* item, const QString& file, Reader read = &readPicture);

private:
    struct Waiting {
        QListWidget*          list;    ///< alive as long as `item` is valid
        QPersistentModelIndex item;
    };

    void finish(const QString& key, const QImage& image);

    const MediaTaskQueue::OwnerId   m_owner;
    QIcon                           m_blank;     ///< keeps the picture's place
    QHash<QString, QPixmap>         m_known;     ///< by file and version
    QHash<QString, QList<Waiting>>  m_waiting;
};

} // namespace rt
