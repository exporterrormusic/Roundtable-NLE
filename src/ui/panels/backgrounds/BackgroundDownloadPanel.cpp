// BackgroundDownloadPanel.cpp — Auto-scanning NikkeBKG panel.
//
// Opens the MEGA folder in the user's browser for manual download.
// Uses QFileSystemWatcher to auto-detect new files in assets/NikkeBKG/
// and refresh the thumbnail grid — no manual "Scan Folder" button needed.

#include "panels/backgrounds/BackgroundDownloadPanel.h"
#include "Theme.h"

#include <QDesktopServices>
#include <QDir>
#include <QFileSystemWatcher>
#include <QIcon>
#include <QImageReader>
#include <QListWidgetItem>
#include <QMouseEvent>
#include <QPixmap>
#include <QPixmapCache>
#include <QDateTime>
#include <QSaveFile>
#include <QFileInfo>
#include <QShowEvent>
#include <QUrl>

#include <spdlog/spdlog.h>

namespace rt {

// Cache key prefix for QPixmapCache entries
static const QString kCacheKeyPrefix = QStringLiteral("nikke_thumb_");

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

    // Stop timers — prevents them firing during destruction
    if (m_batchTimer) m_batchTimer->stop();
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
    if (m_batchTimer) m_batchTimer->stop();
    m_batchQueue.clear();
    m_backgroundGrid->clear();
    if (m_versions.isEmpty()) {
        setStatus(QStringLiteral("No backgrounds found yet"));
        return;
    }

    const auto& tc = Theme::colors();
    QStringList names = m_versions.keys();
    names.sort();
    m_batchTotal = names.size();
    const QDir dir(QString::fromLatin1(kTargetDir));
    for (const auto& name : names) {
        const auto path = dir.absoluteFilePath(name);
        auto* item = new QListWidgetItem(name);
        item->setData(Qt::UserRole, path);
        QPixmap cached;
        const auto key = kCacheKeyPrefix + path + "|" + m_versions.value(name);
        if (QPixmapCache::find(key, &cached))
            item->setIcon(QIcon(cached));
        else
            m_batchQueue.append(m_backgroundGrid->count());
        item->setForeground(tc.textSecondary);
        item->setToolTip(name);
        m_backgroundGrid->addItem(item);
    }
    onSearchChanged();
    if (m_batchQueue.isEmpty()) {
        emit backgroundsDownloaded();
        return;
    }
    setStatus(QStringLiteral("Loading thumbnails: %1/%2\u2026")
              .arg(m_batchTotal - m_batchQueue.size()).arg(m_batchTotal));
    if (!m_batchTimer) {
        m_batchTimer = new QTimer(this);
        m_batchTimer->setInterval(kBatchIntervalMs);
        connect(m_batchTimer, &QTimer::timeout, this, &BackgroundDownloadPanel::processBatch);
    }
    m_batchTimer->start();
}

void BackgroundDownloadPanel::processBatch()
{
    const QDir thumbnails(QString::fromLatin1(kTargetDir) + QStringLiteral("/.thumbnails"));
    for (int i = 0; i < kBatchSize && !m_batchQueue.isEmpty(); ++i) {
        auto* item = m_backgroundGrid->item(m_batchQueue.takeFirst());
        if (!item) continue;
        const auto path = item->data(Qt::UserRole).toString();
        const auto version = m_versions.value(item->text());
        const auto key = kCacheKeyPrefix + path + "|" + version;
        QPixmap thumbnail;
        // Another panel may have filled the cache since this batch was queued.
        if (!QPixmapCache::find(key, &thumbnail)) {
            const auto diskPath = thumbnails.filePath(item->text());
            QImage image;
            if (QFileInfo::exists(diskPath)) {
                QImageReader stored(diskPath, "png");
                image = stored.read();
                if (image.text("RoundtableSource") != version) image = {};
            }
            if (image.isNull()) {
                QImageReader reader(path);
                reader.setScaledSize(QSize(192, 192));
                reader.setAutoTransform(true);
                image = reader.read();
                if (image.isNull()) continue;
                image.setText("RoundtableSource", version);
                if (thumbnails.mkpath(".")) {
                    QSaveFile file(diskPath);
                    if (file.open(QIODevice::WriteOnly) && image.save(&file, "PNG")) file.commit();
                }
            }
            thumbnail = QPixmap::fromImage(image);
            QPixmapCache::insert(key, thumbnail);
        }
        item->setIcon(QIcon(thumbnail));
    }

    if (!m_batchQueue.isEmpty()) {
        setStatus(QStringLiteral("Loading thumbnails: %1/%2\u2026")
                  .arg(m_batchTotal - m_batchQueue.size()).arg(m_batchTotal));
        return;
    }
    m_batchTimer->stop();
    onSearchChanged();
    if (!m_versions.isEmpty()) emit backgroundsDownloaded();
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
