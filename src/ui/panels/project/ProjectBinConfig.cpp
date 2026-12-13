/*
 * ProjectBinConfig.cpp — Configuration setters for ProjectBin.
 * Extracted from ProjectBin.cpp (modularization phase).
 */

#include "QtHelpers.h"
#include "MediaTaskQueue.h"
#include "panels/project/ProjectBin.h"
#include "panels/project/ProjectBinInternal.h"
#include "Theme.h"
#include "widgets/MediaDragTreeWidget.h"
#include "widgets/ThumbnailGrid.h"
#include "project/Project.h"
#include "playback/MediaPool.h"
#include "playback/MediaSourceService.h"
#include "command/CommandStack.h"
#include "command/LambdaCommand.h"

#include <QInputDialog>
#include <QLineEdit>
#include <QHash>
#include <QSignalBlocker>
#include <QTreeWidgetItemIterator>

#include <memory>
#include <unordered_set>

namespace rt {

// -----------------------------------------------------------------------------
//  Configuration
// -----------------------------------------------------------------------------

void ProjectBin::setThumbnailGenerator(ThumbnailGenerator* gen)
{
    m_generator = gen;
    m_grid->setThumbnailGenerator(gen);
}

void ProjectBin::setMediaPool(MediaPool* pool) noexcept
{
    if (m_pool == pool) return;
    cancelMediaRequests();
    if (m_probePool) {
        // Retire copied probe work before its borrowed pool can go away.
        std::unique_lock lock(m_probePool->lifetime);
        m_probePool->pool = nullptr;
    }
    m_probePool.reset();
    if (m_ownedGenerator) {
        if (m_generator == m_ownedGenerator.get()) setThumbnailGenerator(nullptr);
        m_ownedGenerator.reset(); // discards pending work and joins active decodes
    }
    m_pool = pool;
    if (pool) {
        m_probePool = std::make_shared<ProbePool>();
        m_probePool->pool = pool;
    }

    // Create a ThumbnailGenerator if we don't have one yet
    if (pool && !m_generator) {
        m_ownedGenerator = std::make_unique<ThumbnailGenerator>(
            perfProfile().thumbnailThreads, 160, 120);
        m_ownedGenerator->setMediaPool(pool);
        m_ownedGenerator->setCacheDirectory(
            (rt::userDataDir() + "/cache/thumbnails").toStdString());
        setThumbnailGenerator(m_ownedGenerator.get());
    }

    if (m_grid) {
        m_grid->setMediaPool(pool);
        // Handles are local to one MediaPool. Clear both representations
        // in place, including rows hidden by search and nested bin rows.
        QHash<quint64, const ThumbnailItem*> resetRows;
        std::unordered_set<std::filesystem::path> requested;
        for (auto& item : m_grid->mutableItems()) {
            if (item.isFolder) continue;
            item.mediaHandle = 0;
            if (item.filePath.empty() || projectBinIsAdjustmentPath(item.filePath)) continue;
            resetRows.insert(item.itemId, &item);
            // A detach and a canceled in-flight probe both leave zero
            // handles. Rebind each real source once, even in those cases.
            if (pool && (item.type == MediaType::Video || item.type == MediaType::Image ||
                         item.type == MediaType::Audio) && requested.insert(item.filePath).second)
                probeInBackground(item.filePath);
        }
        if (m_listWidget && !m_destroying.load(std::memory_order_acquire)) {
            const QSignalBlocker blocker(m_listWidget);
            for (QTreeWidgetItemIterator it(m_listWidget); *it; ++it) {
                auto* row = *it;
                if (!row->data(0, Qt::UserRole + 1).toULongLong()) continue;
                const auto* item = resetRows.value(row->data(0, kBinItemIdRole).toULongLong());
                if (!item) continue;
                row->setData(0, Qt::UserRole + 1, QVariant::fromValue(quint64(0)));
                row->setToolTip(3, {});
                fillMetadataColumns(row, *item, nullptr);
            }
        }
        if (pool) m_grid->loadVisibleThumbnails();
    }
}

void ProjectBin::cancelMediaRequests() noexcept
{
    if (m_probeOwner) MediaTaskQueue::instance().cancelOwner(m_probeOwner);
    m_probeOwner = 0;
    m_completedProbes.clear();
    if (m_ownedGenerator) m_ownedGenerator->cancelAll();
    if (m_grid) m_grid->setThumbnailGenerator(m_generator);
}

void ProjectBin::setMediaSourceService(MediaSourceService* service) noexcept
{
    m_mediaSources = service;
}

void ProjectBin::setProject(Project* project) noexcept
{
    if (m_project != project) cancelMediaRequests();
    m_project = project;
    if (m_listView) syncListView();
}

void ProjectBin::setProjectName(const QString& name)
{
    if (m_binTabBar && m_binTabBar->count() > 0) {
        m_binTabBar->setTabText(0, name.isEmpty() ? QStringLiteral("Project") : name);
    }
}

void ProjectBin::setCommandStack(CommandStack* stack) noexcept
{
    m_commandStack = stack;
}

void ProjectBin::refreshFileThumbnail(const std::filesystem::path& filePath)
{
    if (m_grid)
        m_grid->refreshItem(filePath);
}

void ProjectBin::createNewBin()
{
    bool ok = false;
    QString name = QInputDialog::getText(this, "New Bin", "Bin name:",
                                         QLineEdit::Normal, "Bin", &ok);
    name = name.trimmed();
    if (!ok || name.isEmpty())
        return;

    // Only create as a sub-bin when a bin is *itself* explicitly selected.
    // We use selectedItems() instead of currentItem() because currentItem()
    // can persist from a previous click even after the user clicks empty
    // space — causing new bins to silently nest inside the last-focused bin.
    QTreeWidgetItem* targetParentBin = nullptr;
    if (m_listWidget) {
        const auto& sel = m_listWidget->selectedItems();
        if (sel.size() == 1 && sel.first()->data(0, Qt::UserRole + 2).toBool())
            targetParentBin = sel.first();
    }

    auto* binItem = projectBinCreateBinItem(name);
    auto addToParent = [this, binItem, targetParentBin]() {
        if (targetParentBin) {
            targetParentBin->addChild(binItem);
            targetParentBin->setExpanded(true);
        } else if (m_listWidget) {
            m_listWidget->addTopLevelItem(binItem);
        }
        if (m_listWidget) {
            m_listWidget->setCurrentItem(binItem);
            m_listWidget->scrollToItem(binItem);
        }
    };
    auto removeFromParent = [this, binItem, targetParentBin]() {
        if (targetParentBin) {
            int idx = targetParentBin->indexOfChild(binItem);
            if (idx >= 0) targetParentBin->takeChild(idx);
        } else if (m_listWidget) {
            int idx = m_listWidget->indexOfTopLevelItem(binItem);
            if (idx >= 0) m_listWidget->takeTopLevelItem(idx);
        }
    };

    // Route through the command stack so Ctrl+Z removes the new bin and
    // redo re-adds it to the same parent. The QTreeWidgetItem* is owned
    // either by the tree (when added) or by no one (after take) — the
    // command keeps a reference, deleting it only when the command
    // itself dies while the item is detached.
    if (m_commandStack) {
        auto cmd = std::make_unique<LambdaCommand>(
            std::string("New Bin"),
            addToParent,
            removeFromParent);
        m_commandStack->execute(std::move(cmd));
    } else {
        addToParent();
    }
}

// -----------------------------------------------------------------------------
//  Size
// -----------------------------------------------------------------------------

QSize ProjectBin::sizeHint() const
{
    return QSize(320, 450);
}

} // namespace rt
