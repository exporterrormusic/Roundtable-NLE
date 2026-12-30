// BackgroundDownloadPanel.cpp — Auto-scanning NikkeBKG panel.
//
// Opens the MEGA folder in the user's browser for manual download.
// Uses QFileSystemWatcher to auto-detect new files in assets/NikkeBKG/
// and refresh the thumbnail grid — no manual "Scan Folder" button needed.

#include "panels/backgrounds/BackgroundDownloadPanel.h"
#include "MediaTaskQueue.h"
#include "Theme.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileSystemWatcher>
#include <QIcon>
#include <QImageReader>
#include <QListWidgetItem>
#include <QMouseEvent>
#include <QPixmap>
#include <QPixmapCache>
#include <QPointer>
#include <QDateTime>
#include <QSaveFile>
#include <QFileInfo>
#include <QShowEvent>
#include <QUrl>

#include <spdlog/spdlog.h>

namespace rt {

// Cache key prefix for QPixmapCache entries
static const QString kCacheKeyPrefix = QStringLiteral("nikke_thumb_");

/// The thumbnail stored in `stored`, if it was made from this `version` of the
/// picture. Otherwise a new one, stored there for the next time. Decoding a
/// folder of full-size pictures takes seconds: for a worker thread.
static QImage loadThumbnail(const QString& picture, const QString& stored,
                            const QString& version)
{
    if (QFileInfo::exists(stored)) {
        const QImage image = QImageReader(stored, "png").read();
        if (!image.isNull() && image.text("RoundtableSource") == version) return image;
    }
    QImageReader reader(picture);
    reader.setScaledSize(QSize(192, 192));
    reader.setAutoTransform(true);
    QImage image = reader.read();
    if (image.isNull()) return image;
    image.setText("RoundtableSource", version);
    if (QDir().mkpath(QFileInfo(stored).path())) {
        QSaveFile file(stored);
        if (file.open(QIODevice::WriteOnly) && image.save(&file, "PNG")) file.commit();
    }
    return image;
}

// ═════════════════════════════════════════════════════════════════════════════
// BackgroundGridWidget — custom list widget supporting drag + double-click
// ═════════════════════════════════════════════════════════════════════════════

QMimeData* BackgroundGridWidget::mimeData(const QList<QListWidgetItem*>& items) const
{
    if (items.isEmpty()) return nullptr;
    auto* item = items.first();
    if (!item || !(item->flags() & Qt::ItemIsDragEnabled))
        return nullptr;

    const QString filePath = item->data(Qt::UserRole).toString();
    if (filePath.isEmpty()) return nullptr;

    auto* md = new QMimeData;

    // Provide application/x-roundtable-asset for ShotComposer compatibility
    // Use the full file path (e.g. "assets/NikkeBKG/NikkeRoom.png") instead of
    // just the basename, so the drop handler can resolve the file correctly.
    // This matches how the normal backgrounds panel passes the relative path
    // and how the double-click handler emits the full path.
    QByteArray payload;
    QDataStream ds(&payload, QIODevice::WriteOnly);
    ds << QStringLiteral("background") << filePath;
    md->setData("application/x-roundtable-asset", payload);

    // Provide file URLs for Timeline / universal drop support
    md->setUrls({QUrl::fromLocalFile(filePath)});

    return md;
}

void BackgroundGridWidget::mouseDoubleClickEvent(QMouseEvent* event)
{
    QListWidget::mouseDoubleClickEvent(event);
    auto* item = itemAt(event->pos());
    if (item) {
        const QString path = item->data(Qt::UserRole).toString();
        if (!path.isEmpty())
            emit backgroundActivated(path);
    }
}

// ═════════════════════════════════════════════════════════════════════════════

BackgroundDownloadPanel::BackgroundDownloadPanel(QWidget* parent)
    : QWidget(parent)
    , m_taskOwner(MediaTaskQueue::instance().createOwner())
{
    setupUI();
    // No scanning, no file watcher, no timers — absolutely nothing
    // that could slow down startup. Everything initializes lazily
    // the first time the panel is shown or when the user switches
    // to the NikkeBKG tab.
}

BackgroundDownloadPanel::~BackgroundDownloadPanel()
{
    m_destroying.store(true, std::memory_order_release);

    MediaTaskQueue::instance().cancelOwner(m_taskOwner);
    if (m_scanDebounce) m_scanDebounce->stop();
}

void BackgroundDownloadPanel::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    // First time this panel is shown (user clicked the NikkeBKG tab),
    // do the actual scanning and file watching — never during startup.
    lazyInit();
}

void BackgroundDownloadPanel::onOpenMegaClicked()
{
    QDesktopServices::openUrl(QUrl(QString::fromLatin1(kMegaUrl)));
    setStatus(QStringLiteral("Opened MEGA in your browser. Download and place files in assets/NikkeBKG/"));
}

// ═════════════════════════════════════════════════════════════════════════════
// Lazy init — called once on first show
// ═════════════════════════════════════════════════════════════════════════════

void BackgroundDownloadPanel::lazyInit()
{
    if (m_initDone) return;
    m_initDone = true;

    scanLocalFiles();
    startPopulateGrid();
    startWatching();
}

void BackgroundDownloadPanel::startPopulateGrid()
{
    MediaTaskQueue::instance().cancelOwner(m_taskOwner);
    ++m_populate;
    m_loading = 0;
    m_backgroundGrid->clear();
    if (m_versions.isEmpty()) {
        setStatus(QStringLiteral("No backgrounds found yet"));
        return;
    }

    const auto& tc = Theme::colors();
    QStringList names = m_versions.keys();
    names.sort();
    const QDir dir(QString::fromLatin1(kTargetDir));
    for (const auto& name : names) {
        const auto path = dir.absoluteFilePath(name);
        auto* item = new QListWidgetItem(name);
        item->setData(Qt::UserRole, path);
        item->setForeground(tc.textSecondary);
        item->setToolTip(name);
        m_backgroundGrid->addItem(item);
        QPixmap cached;
        const auto key = kCacheKeyPrefix + path + "|" + m_versions.value(name);
        if (QPixmapCache::find(key, &cached))
            item->setIcon(QIcon(cached));
        else if (requestThumbnail(m_backgroundGrid->count() - 1, key))
            ++m_loading;
    }
    onSearchChanged();
    if (m_loading > 0)
        showLoadingStatus();
    else
        emit backgroundsDownloaded();
}

bool BackgroundDownloadPanel::requestThumbnail(int row, const QString& cacheKey)
{
    const auto* item = m_backgroundGrid->item(row);
    const QString path    = item->data(Qt::UserRole).toString();
    const QString version = m_versions.value(item->text());
    const QString stored  = QFileInfo(path).dir().filePath(".thumbnails/" + item->text());
    // Two of these panels exist. They share the work through the task's key.
    return MediaTaskQueue::instance().submit<QImage>(
        m_taskOwner, cacheKey.toStdString(), MediaTaskQueue::Priority::Background,
        [path, stored, version](std::stop_token) {
            return MediaTaskQueue::Result<QImage>::success(loadThumbnail(path, stored, version));
        },
        [self = QPointer<BackgroundDownloadPanel>(this), populate = m_populate, row,
         cacheKey](MediaTaskQueue::Result<QImage> result) {
            auto* app = QCoreApplication::instance();
            if (!app) return;
            QMetaObject::invokeMethod(app, [self, populate, row, cacheKey,
                                            image = result.value ? *result.value : QImage()] {
                if (self) self->onThumbnail(populate, row, cacheKey, image);
            }, Qt::QueuedConnection);
        });
}

void BackgroundDownloadPanel::onThumbnail(uint64_t populate, int row,
                                          const QString& cacheKey, const QImage& image)
{
    if (populate != m_populate) return;
    if (!image.isNull()) {
        const QPixmap thumbnail = QPixmap::fromImage(image);
        QPixmapCache::insert(cacheKey, thumbnail);
        m_backgroundGrid->item(row)->setIcon(QIcon(thumbnail));
    }
    if (--m_loading > 0) {
        showLoadingStatus();
        return;
    }
    onSearchChanged();
    emit backgroundsDownloaded();
}

void BackgroundDownloadPanel::showLoadingStatus()
{
    const int total = m_backgroundGrid->count();
    setStatus(QStringLiteral("Loading thumbnails: %1/%2\u2026").arg(total - m_loading).arg(total));
}

void BackgroundDownloadPanel::startWatching()
{
    m_fileWatcher = new QFileSystemWatcher(this);
    m_scanDebounce = new QTimer(this);
    m_scanDebounce->setSingleShot(true);
    m_scanDebounce->setInterval(500);

    connect(m_scanDebounce, &QTimer::timeout, this, [this]() {
        if (m_destroying.load(std::memory_order_acquire)) return;
        const auto before = m_versions;
        scanLocalFiles();
        if (m_versions != before) {
            startPopulateGrid();
            if (!m_versions.isEmpty()) emit backgroundsDownloaded();
        }
    });

    connect(m_fileWatcher, &QFileSystemWatcher::directoryChanged,
            this, [this]() { if (m_destroying.load(std::memory_order_acquire)) return; m_scanDebounce->start(); });

    // Watch the target directory (create it first if needed)
    QString dirPath = QString::fromLatin1(kTargetDir);
    QDir().mkpath(dirPath);
    QDir targetDir(dirPath);
    if (targetDir.exists())
        m_fileWatcher->addPath(targetDir.absolutePath());
}

void BackgroundDownloadPanel::scanLocalFiles()
{
    m_versions.clear();
    const QDir targetDir(QString::fromLatin1(kTargetDir));
    const QStringList filters = {"*.png", "*.jpg", "*.jpeg", "*.webp"};
    for (const auto& file : targetDir.entryInfoList(filters, QDir::Files, QDir::Unsorted)) {
        m_versions.insert(file.fileName(), QString::number(file.size()) + "-"
            + QString::number(file.lastModified().toMSecsSinceEpoch()));
    }
}

void BackgroundDownloadPanel::setStatus(const QString& text)
{
    if (m_statusLabel) m_statusLabel->setText(text);
}

// ═════════════════════════════════════════════════════════════════════════════
// Search — filter grid items as user types
// ═════════════════════════════════════════════════════════════════════════════

void BackgroundDownloadPanel::onSearchChanged()
{
    const QString filter = m_searchEdit ? m_searchEdit->text().trimmed().toLower() : QString();

    int visible = 0;
    for (int i = 0; i < m_backgroundGrid->count(); ++i) {
        QListWidgetItem* item = m_backgroundGrid->item(i);
        if (!item) continue;
        bool matches = filter.isEmpty() ||
                       item->text().toLower().contains(filter);
        item->setHidden(!matches);
        if (matches) ++visible;
    }

    if (!filter.isEmpty())
        setStatus(QStringLiteral("%1 of %2 backgrounds").arg(visible).arg(m_versions.size()));
    else
        setStatus(QStringLiteral("%1 background%2 in folder")
                  .arg(m_versions.size())
                  .arg(m_versions.size() == 1 ? QString() : QStringLiteral("s")));
}

} // namespace rt
