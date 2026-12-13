/*
 * RelinkMediaDialog.cpp — Premiere Pro-style media relink UI.
 */

#include "dialogs/RelinkMediaDialog.h"
#include "PathUtils.h"
#include "project/AssetDatabase.h"
#include "playback/MediaPool.h"
#include "Theme.h"
#include "MediaTaskQueue.h"

#include <QCoreApplication>
#include <QPointer>
#include <unordered_map>
#include <unordered_set>

#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QMessageBox>
#include <QVBoxLayout>

namespace rt {

RelinkMediaDialog::RelinkMediaDialog(AssetDatabase* assetDb,
                                     MediaPool* pool,
                                     QWidget* parent)
    : QDialog(parent)
    , m_assetDb(assetDb)
    , m_pool(pool)
{
    connect(this, &QDialog::finished, this, [this] {
        if (m_search) MediaTaskQueue::instance().cancelOwner(m_search);
        m_search = 0;
    });
    setWindowTitle(tr("Link Media"));
    setMinimumSize(600, 400);

    auto* layout = new QVBoxLayout(this);

    auto* infoLabel = new QLabel(
        tr("The following media files are offline. Select an item and click "
           "\"Locate\" to find the file, or \"Relink All\" to search a folder."),
        this);
    infoLabel->setWordWrap(true);
    layout->addWidget(infoLabel);

    m_tree = new QTreeWidget(this);
    m_tree->setHeaderLabels({tr("Name"), tr("Original Path"), tr("Status")});
    m_tree->header()->setStretchLastSection(false);
    m_tree->header()->setSectionResizeMode(0, QHeaderView::Interactive);
    m_tree->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_tree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tree->setRootIsDecorated(false);
    m_tree->setAlternatingRowColors(true);
    layout->addWidget(m_tree, 1);

    auto* buttonRow = new QHBoxLayout;
    m_relinkBtn = new QPushButton(tr("Locate..."), this);
    m_relinkBtn->setProperty("buttonRole", "primary");
    m_relinkBtn->setToolTip(tr("Browse for the selected file"));
    m_relinkAllBtn = new QPushButton(tr("Relink All..."), this);
    m_relinkAllBtn->setProperty("buttonRole", "secondary");
    m_relinkAllBtn->setToolTip(tr("Search a folder for all offline files by name"));
    buttonRow->addWidget(m_relinkBtn);
    buttonRow->addWidget(m_relinkAllBtn);
    buttonRow->addStretch();

    m_statusLabel = new QLabel(this);
    buttonRow->addWidget(m_statusLabel);
    buttonRow->addStretch();

    m_closeBtn = new QPushButton(tr("Close"), this);
    buttonRow->addWidget(m_closeBtn);
    layout->addLayout(buttonRow);

    connect(m_relinkBtn, &QPushButton::clicked, this, &RelinkMediaDialog::relinkSelected);
    connect(m_relinkAllBtn, &QPushButton::clicked, this, &RelinkMediaDialog::relinkAll);
    connect(m_closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, &RelinkMediaDialog::locateFile);

    populateList();
}

RelinkMediaDialog::~RelinkMediaDialog()
{
    if (m_search) MediaTaskQueue::instance().cancelOwner(m_search);
}

void RelinkMediaDialog::populateList()
{
    m_tree->clear();
    if (!m_assetDb) return;

    auto offlineIds = m_assetDb->findOfflineAssets();
    for (uint64_t id : offlineIds) {
        const auto* entry = m_assetDb->findById(id);
        if (!entry) continue;

        auto* item = new QTreeWidgetItem;
        item->setText(0, QString::fromStdString(entry->name));
        item->setText(1, QString::fromStdString(pathToUtf8(entry->absolutePath)));
        item->setText(2, tr("Offline"));
        item->setForeground(2, Theme::colors().error);
        item->setData(0, Qt::UserRole, QVariant::fromValue(static_cast<quint64>(id)));
        m_tree->addTopLevelItem(item);
    }

    int count = m_tree->topLevelItemCount();
    m_statusLabel->setText(count == 0
        ? tr("All media online")
        : tr("%1 offline file(s)").arg(count));

    m_relinkBtn->setEnabled(count > 0);
    m_relinkAllBtn->setEnabled(count > 0);
}

void RelinkMediaDialog::relinkSelected()
{
    auto selected = m_tree->selectedItems();
    if (selected.isEmpty()) {
        // If nothing selected, treat as locate for the first item
        if (m_tree->topLevelItemCount() > 0)
            locateFile(m_tree->topLevelItem(0));
        return;
    }

    for (auto* item : selected)
        locateFile(item);
}

void RelinkMediaDialog::relinkAll()
{
    QString dir = QFileDialog::getExistingDirectory(
        this, tr("Select folder to search for offline media"));
    if (dir.isEmpty()) return;

    using Paths = std::unordered_map<std::string, std::filesystem::path>;
    using Result = MediaTaskQueue::Result<Paths>;
    std::unordered_map<uint64_t, std::filesystem::path> originals;
    std::unordered_set<std::string> wanted;
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
        auto* item = m_tree->topLevelItem(i);
        const auto id = item->data(0, Qt::UserRole).toULongLong();
        if (const auto* entry = m_assetDb->findById(id)) {
            originals.emplace(id, entry->absolutePath);
            wanted.insert(pathToUtf8(entry->absolutePath.filename()));
        }
    }

    auto& queue = MediaTaskQueue::instance();
    if (m_search) queue.cancelOwner(m_search);
    const auto owner = m_search = queue.createOwner();
    QPointer<RelinkMediaDialog> self(this);
    const auto root = utf8ToPath(dir.toStdString());
    const bool accepted = queue.submit<Paths>(
        owner, "relink:" + std::to_string(owner), MediaTaskQueue::Priority::Interactive,
        [root, wanted = std::move(wanted)](std::stop_token stop) mutable {
            namespace fs = std::filesystem;
            Paths matches;
            std::error_code ec;
            for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end && !wanted.empty(); it.increment(ec)) {
                if (stop.stop_requested()) return Result::failure("canceled");
                auto name = pathToUtf8(it->path().filename());
                if (!wanted.contains(name)) continue;
                std::error_code status;
                if (it->is_regular_file(status) && !status) {
                    // Preserve first-match behavior even with duplicate basenames.
                    matches.emplace(name, it->path());
                    wanted.erase(name);
                }
            }
            return Result::success(std::move(matches));
        },
        [self, owner, originals = std::move(originals)](Result result) {
            QMetaObject::invokeMethod(QCoreApplication::instance(), [self, owner, result, originals] {
                if (!self || self->m_search != owner) return;
                self->m_search = 0;
                int found = 0;
                auto* tree = self->m_tree;
                for (int i = tree->topLevelItemCount() - 1; result.succeeded() && i >= 0; --i) {
                    auto* item = tree->topLevelItem(i);
                    const auto id = item->data(0, Qt::UserRole).toULongLong();
                    const auto* entry = self->m_assetDb->findById(id);
                    const auto original = originals.find(id);
                    if (!entry || original == originals.end() || original->second != entry->absolutePath)
                        continue;
                    const auto match = result.value->find(pathToUtf8(entry->absolutePath.filename()));
                    if (match == result.value->end() || !self->m_assetDb->relinkAsset(id, match->second))
                        continue;
                    self->m_relinked.push_back(id);
                    item->setText(2, tr("Relinked"));
                    item->setForeground(2, Theme::colors().success);
                    item->setText(1, QString::fromStdString(pathToUtf8(match->second)));
                    ++found;
                }
                self->m_statusLabel->setText(tr("Relinked %1 of %2 files")
                    .arg(found).arg(tree->topLevelItemCount()));
            }, Qt::QueuedConnection);
        });
    if (!accepted) m_search = 0;
}

void RelinkMediaDialog::locateFile(QTreeWidgetItem* item)
{
    if (!item) return;
    uint64_t id = item->data(0, Qt::UserRole).toULongLong();
    const auto* entry = m_assetDb->findById(id);
    if (!entry) return;

    QString filter = tr("Media Files (*.mov *.mp4 *.avi *.mkv *.webm *.wav *.flac *.mp3 *.png *.jpg *.jpeg *.tiff *.bmp);;All Files (*)");
    QString file = QFileDialog::getOpenFileName(
        this,
        tr("Locate \"%1\"").arg(QString::fromStdString(entry->name)),
        QString::fromStdString(pathToUtf8(entry->absolutePath.parent_path())),
        filter);
    if (file.isEmpty()) return;

    if (m_assetDb->relinkAsset(id, utf8ToPath(file.toStdString()))) {
        m_relinked.push_back(id);
        item->setText(1, file);
        item->setText(2, tr("Relinked"));
        item->setForeground(2, Theme::colors().success);

        int remaining = 0;
        for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
            if (m_tree->topLevelItem(i)->text(2) == tr("Offline"))
                ++remaining;
        }
        m_statusLabel->setText(remaining == 0
            ? tr("All media relinked!")
            : tr("%1 offline file(s) remaining").arg(remaining));
    }
}

} // namespace rt
