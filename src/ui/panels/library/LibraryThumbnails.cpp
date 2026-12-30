#include "panels/library/LibraryThumbnails.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFileInfo>
#include <QImageReader>
#include <QListWidget>
#include <QPointer>

namespace rt {

QImage LibraryThumbnails::readPicture(const QString& file)
{
    QImageReader reader(file);
    const QSize size = reader.size();
    if (size.width() > kSide || size.height() > kSide)
        reader.setScaledSize(size.scaled(kSide, kSide, Qt::KeepAspectRatio));
    return reader.read();
}

LibraryThumbnails::LibraryThumbnails(QObject* parent)
    : QObject(parent)
    , m_owner(MediaTaskQueue::instance().createOwner())
{
    QPixmap blank(kSide, kSide * 9 / 16);
    blank.fill(Qt::transparent);
    m_blank = QIcon(blank);
}

LibraryThumbnails::~LibraryThumbnails()
{
    MediaTaskQueue::instance().cancelOwner(m_owner);
}

void LibraryThumbnails::show(QListWidgetItem* item, const QString& file, Reader read)
{
    const QFileInfo info(file);
    const QString key = QStringLiteral("library-thumbnail|%1|%2|%3")
        .arg(info.absoluteFilePath(), QString::number(info.lastModified().toMSecsSinceEpoch()),
             QString::number(info.size()));
    if (const auto known = m_known.constFind(key); known != m_known.cend()) {
        item->setIcon(QIcon(*known));
        return;
    }
    item->setIcon(m_blank);
    auto* list = item->listWidget();
    auto& waiting = m_waiting[key];
    waiting.append({list, list->indexFromItem(item)});
    if (waiting.size() > 1) return;   // on its way for an earlier item

    const bool accepted = MediaTaskQueue::instance().submit<QImage>(
        m_owner, key.toStdString(), MediaTaskQueue::Priority::Visible,
        [file, read](std::stop_token) {
            QImage image = read(file);
            if (image.width() > kSide || image.height() > kSide)
                image = image.scaled(kSide, kSide, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            return MediaTaskQueue::Result<QImage>::success(std::move(image));
        },
        [self = QPointer<LibraryThumbnails>(this), key](MediaTaskQueue::Result<QImage> result) {
            auto* app = QCoreApplication::instance();
            if (!app) return;
            QMetaObject::invokeMethod(app, [self, key, image = result.value ? *result.value : QImage()] {
                if (self) self->finish(key, image);
            }, Qt::QueuedConnection);
        });
    if (!accepted) m_waiting.remove(key);
}

void LibraryThumbnails::finish(const QString& key, const QImage& image)
{
    const auto waiting = m_waiting.take(key);
    if (image.isNull()) return;   // read again when the list is filled again
    const QPixmap picture = QPixmap::fromImage(image);
    m_known.insert(key, picture);
    for (const auto& [list, index] : waiting)
        if (index.isValid()) list->itemFromIndex(index)->setIcon(QIcon(picture));
}

} // namespace rt
