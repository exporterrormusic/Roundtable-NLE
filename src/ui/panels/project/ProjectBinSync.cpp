/*
 * ProjectBinSync.cpp - View synchronization extracted from ProjectBin.cpp.
 *
 * Contains: syncListView() (bin/sequence/media tree rebuild),
 * syncIconView() (icon-view bin navigation), and refreshSequences().
 */

#include "panels/project/ProjectBin.h"
#include <QSignalBlocker>
#include "PathUtils.h"
#include "Theme.h"
#include "widgets/MediaDragTreeWidget.h"
#include "widgets/ThumbnailGrid.h"
#include "project/Project.h"
#include "project/Settings.h"
#include "timeline/Timeline.h"
#include "timeline/AudioClip.h"
#include "playback/MediaPool.h"

#include <QLineEdit>
#include <QItemSelectionModel>
#include <QPainter>
#include <QPainterPath>
#include <QTreeWidgetItem>
#include <QImage>
#include <QPixmap>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

#include "panels/project/ProjectBinInternal.h"

namespace rt {

void ProjectBin::fillMetadataColumns(QTreeWidgetItem* row, const ThumbnailItem& item,
                                     const VideoStreamInfo* info)
{
    if (info) {
        // Duration
        if (info->duration > 0.0) {
            double fps = (info->fps > 0.0) ? info->fps : 24.0;
            int totalFrames = static_cast<int>(info->duration * fps);
            int hh = totalFrames / (3600 * static_cast<int>(fps));
            int mm = (totalFrames / (60 * static_cast<int>(fps))) % 60;
            int ss = (totalFrames / static_cast<int>(fps)) % 60;
            int ff = totalFrames % static_cast<int>(fps);
            row->setText(2, QString("%1:%2:%3:%4")
                .arg(hh, 2, 10, QChar('0'))
                .arg(mm, 2, 10, QChar('0'))
                .arg(ss, 2, 10, QChar('0'))
                .arg(ff, 2, 10, QChar('0')));
        } else {
            row->setText(2, "--:--:--:--");
        }

        // Frame rate.  VFR sources get a "VFR" badge + explanatory
        // tooltip (Phase 4.3a): the reported rate is the AVERAGE and
        // frame timing is uneven.  Playback/export are time-anchored
        // (seek-by-PTS), so this does NOT desync audio, but frame
        // stepping can look slightly irregular; Interpret Footage lets
        // the user assume a constant rate.
        if (info->fps > 0.0) {
            QString fpsText = QString::number(info->fps, 'f',
                (info->fps == std::floor(info->fps)) ? 0 : 2);
            if (info->isVFR) {
                fpsText += QStringLiteral(" VFR");
                row->setToolTip(3, tr(
                    "Variable frame rate detected — %1 fps is the average. "
                    "Frame timing is uneven, so stepping may look slightly "
                    "irregular (audio stays in sync). Use Interpret Footage "
                    "to assume a constant rate.")
                    .arg(QString::number(info->fps, 'f', 2)));
            }
            row->setText(3, fpsText);
        } else {
            row->setText(3, "--");
        }

        // Resolution
        if (info->width > 0 && info->height > 0)
            row->setText(4, QStringLiteral("%1x%2").arg(info->width).arg(info->height));
        else
            row->setText(4, "");

        // Sample rate (audio files — use project audio sample rate)
        if (item.type == MediaType::Audio && info->hasAudio && m_project)
            row->setText(5, QString("%1 Hz")
                .arg(m_project->settings().audioFormat().sampleRate));
        else
            row->setText(5, "");
    } else {
        row->setText(2, "--:--:--:--");
        row->setText(3, "--");
        row->setText(4, (item.type == MediaType::Video || item.type == MediaType::Image) ? "--" : "");
        row->setText(5, (item.type == MediaType::Audio) ? "--" : "");
    }

    // Store media type and frame count for hover-scrub
    row->setData(0, kMediaTypeRole, static_cast<int>(item.type));
    if (info && info->frameCount > 0)
        row->setData(0, kFrameCountRole, QVariant::fromValue(info->frameCount));
}

// Keep the tree (and its stable bin IDs) alive across keystrokes. The
// folder model must still see filtered children when it saves membership.
void ProjectBin::applyListSearch()
{
    const QString query = m_searchField->text().trimmed();
    const bool searching = !query.isEmpty();
    int count = 0;
    constexpr int expandedRole = Qt::UserRole + 124;
    const QSignalBlocker blocker(m_listWidget);
    bool currentHidden = false;
    const auto visit = [&](auto&& recurse, QTreeWidgetItem* row) -> bool {
        if (row->data(0, Qt::UserRole + 2).toBool()) {
            bool match = false;
            for (int i = 0; i < row->childCount(); ++i)
                match |= recurse(recurse, row->child(i));
            if (searching) {
                if (!row->data(0, expandedRole).isValid())
                    row->setData(0, expandedRole, row->isExpanded());
                row->setExpanded(match);
            } else if (auto saved = row->data(0, expandedRole); saved.isValid()) {
                row->setExpanded(saved.toBool());
                row->setData(0, expandedRole, {});
            }
            return match;
        }
        const bool show = !searching || row->data(0, Qt::UserRole + 3).toBool()
                        || row->text(0).contains(query, Qt::CaseInsensitive);
        if (!show) {
            // QTreeWidget retains a hidden current index. Do not let a
            // subsequent Delete or rename operate on an invisible item.
            if (row == m_listWidget->currentItem()) currentHidden = true;
            if (row->isSelected()) row->setSelected(false);
        }
        if (row->isHidden() == show) row->setHidden(!show);
        if (show) ++count;
        return show;
    };
    for (int i = 0; i < m_listWidget->topLevelItemCount(); ++i)
        visit(visit, m_listWidget->topLevelItem(i));
    if (currentHidden) {
        // Preserve other matches in a multiselection. Never automatically
        // select a search result the user did not select.
        const auto remaining = m_listWidget->selectedItems();
        m_listWidget->setCurrentItem(remaining.isEmpty() ? nullptr : remaining.front(),
                                     0, QItemSelectionModel::NoUpdate);
    }
    m_statusLabel->setText(QString("%1 items").arg(count));
}

void ProjectBin::syncListView(const std::vector<BinFolderState>* savedFoldersOverride)
{
    // Abort any in-progress inline rename before we delete every item out
    // from under it (a deferred editor commit would otherwise write into freed
    // memory). Then block itemChanged to prevent false rename triggers.
    m_listWidget->cancelPendingRename();
    m_listWidget->blockSignals(true);

    const auto savedFolders = savedFoldersOverride ? *savedFoldersOverride : binFolderState();

    m_listWidget->clear();
    m_dropHighlightItem = nullptr;  // tree items destroyed by clear()

    // -- Sequences (shown at top, like Premiere Pro) ---------------------
    if (m_project && (m_activeType == MediaType::Unknown)) {
        for (size_t si = 0; si < m_project->sequenceCount(); ++si) {
            const Timeline* seq = m_project->sequence(si);
            if (!seq) continue;

            auto* seqItem = new NaturalTreeWidgetItem();
            seqItem->setText(0, QString::fromStdString(seq->name()));
            seqItem->setText(1, "Sequence");
            seqItem->setIcon(0, makePremiereBinIcon(kLabelSequence, "sequence"));
            seqItem->setData(0, Qt::UserRole + 10, QVariant::fromValue(kLabelSequence));
            seqItem->setData(0, Qt::UserRole + 3, true);   // isSequence flag
            seqItem->setData(0, Qt::UserRole + 4, QVariant::fromValue(static_cast<quint64>(si)));
            seqItem->setData(0, Qt::UserRole + 5, QVariant::fromValue(static_cast<qlonglong>(seq->duration())));
            // Pre-compute whether this sequence contains any audio clips
            // so drag-preview ghosts can omit the audio track when none exist.
            {
                bool hasAudio = false;
                for (size_t ti = 0; ti < seq->trackCount() && !hasAudio; ++ti) {
                    auto* trk = seq->track(ti);
                    if (!trk || trk->type() != TrackType::Audio) continue;
                    for (size_t ci = 0; ci < trk->clipCount(); ++ci) {
                        auto* c = trk->clip(ci);
                        if (c && dynamic_cast<const AudioClip*>(c) && c->isEnabled()) {
                            hasAudio = true; break;
                        }
                    }
                }
                seqItem->setData(0, Qt::UserRole + 7, hasAudio);
            }
            // Sequences are draggable but NOT drop targets
            seqItem->setFlags((seqItem->flags() & ~Qt::ItemIsDropEnabled) | Qt::ItemIsEditable);

            // Bold the active sequence
            if (si == m_project->activeSequenceIndex()) {
                QFont f = seqItem->font(0);
                f.setBold(true);
                seqItem->setFont(0, f);
            }

            // Sequence metadata
            int trackCount = static_cast<int>(seq->trackCount());
            {
                // Duration from timeline length
                TimeTick durTicks = seq->duration();
                double durSec = ticksToSeconds(durTicks);
                double seqFps = seq->settings().frameRate();
                if (seqFps <= 0.0) seqFps = 24.0;
                int totalFrames = static_cast<int>(durSec * seqFps);
                int hh = totalFrames / (3600 * static_cast<int>(seqFps));
                int mm = (totalFrames / (60 * static_cast<int>(seqFps))) % 60;
                int ss = (totalFrames / static_cast<int>(seqFps)) % 60;
                int ff = totalFrames % static_cast<int>(seqFps);
                seqItem->setText(2, QString("%1:%2:%3:%4  (%5 tracks)")
                    .arg(hh, 2, 10, QChar('0'))
                    .arg(mm, 2, 10, QChar('0'))
                    .arg(ss, 2, 10, QChar('0'))
                    .arg(ff, 2, 10, QChar('0'))
                    .arg(trackCount));

                // FPS and resolution from THIS sequence's own settings
                seqItem->setText(3, QString::number(seqFps, 'f',
                    (seqFps == std::floor(seqFps)) ? 0 : 2));
                const auto& res = seq->settings().resolution();
                seqItem->setText(4, QStringLiteral("%1x%2").arg(res.width).arg(res.height));
                seqItem->setText(5, "");
            }

            m_listWidget->addTopLevelItem(seqItem);
        }
    }

    // -- Media items -----------------------------------------------------
    const auto& items = m_grid->items();

    for (const auto& item : items)
    {
        // Skip folder items — they are synthetic icon-view items, not real media
        if (item.isFolder)
            continue;

        const bool isAdjustment = projectBinIsAdjustmentPath(item.filePath);

        // Apply type filter (adjustment layers only show on the "All" tab —
        // they aren't a media type, so they shouldn't appear under Video/etc.)
        if (m_activeType != MediaType::Unknown) {
            if (isAdjustment || item.type != m_activeType)
                continue;
        }

        auto* treeItem = new NaturalTreeWidgetItem();

        // Name column — use displayName if set, otherwise filename
        QString name = item.displayName.isEmpty()
            ? QString::fromStdString(pathToUtf8(item.filePath.filename()))
            : item.displayName;
        treeItem->setText(0, name);
        treeItem->setData(0, Qt::UserRole, QString::fromStdString(pathToUtf8(item.filePath)));
        treeItem->setData(0, Qt::UserRole + 1, QVariant::fromValue(item.mediaHandle));
        treeItem->setData(0, kBinItemIdRole,
                          QVariant::fromValue(static_cast<qulonglong>(item.itemId)));
        // Media items are draggable but NOT drop targets
        treeItem->setFlags((treeItem->flags() & ~Qt::ItemIsDropEnabled) | Qt::ItemIsEditable);

        // Premiere Pro-style type icon and label color bar
        QColor itemLabelColor;
        if (isAdjustment) {
            itemLabelColor = kLabelAdjustment;
        } else if (item.labelColor != 0xFF888888) {
            itemLabelColor = QColor::fromRgba(item.labelColor);
        } else {
            itemLabelColor = premiereDefaultLabel(item.type);
        }
        treeItem->setData(0, Qt::UserRole + 10, QVariant::fromValue(itemLabelColor));

        // Type-specific icon
        QString shape;
        if (isAdjustment) {
            shape = "adjustment";
        } else {
            switch (item.type) {
            case MediaType::Video: shape = "video"; break;
            case MediaType::Audio: shape = "audio"; break;
            case MediaType::Image: shape = "image"; break;
            case MediaType::Spine: shape = "spine"; break;
            default:               shape = "file";  break;
            }
        }
        treeItem->setIcon(0, makePremiereBinIcon(itemLabelColor, shape));

        // Media Offline indicator — only flag if both: no valid media handle
        // AND file not found on disk (a valid handle means MediaPool opened it)
        // Adjustment layers are synthetic — never offline.
        bool isOffline = !isAdjustment &&
            (item.mediaHandle == 0) &&
            !item.filePath.empty() &&
            !std::filesystem::exists(item.filePath);
        if (isOffline) {
            treeItem->setForeground(0, Theme::colors().error);
            treeItem->setForeground(1, Theme::colors().error);
            QFont offlineFont = treeItem->font(0);
            offlineFont.setItalic(true);
            treeItem->setFont(0, offlineFont);
            treeItem->setToolTip(0, QStringLiteral("Media Offline — ") +
                QString::fromStdString(pathToUtf8(item.filePath)));
        }

        // Type column
        QString typeStr;
        if (isAdjustment) {
            typeStr = "Adjustment";
        } else {
            switch (item.type)
            {
            case MediaType::Video: typeStr = "Video"; break;
            case MediaType::Image: typeStr = "Image"; break;
            case MediaType::Audio: typeStr = "Audio"; break;
            case MediaType::Spine: typeStr = "Spine"; break;
            default:               typeStr = "Unknown"; break;
            }
        }
        treeItem->setText(1, typeStr);

        // Mark synthetic adjustment-layer items so the drag widget can emit
        // the right MIME type and the timeline drop handler knows what to
        // create. Read by MediaDragTreeWidget::startDrag().
        if (isAdjustment) {
            treeItem->setData(0, Qt::UserRole + 6, true);
            treeItem->setData(0, Qt::UserRole + 7, name);
        }

        // Metadata columns from MediaPool (adjustment layers have no source
        // and never get queried). Leave the metadata columns blank for them
        // — duration is sequence-driven, not item-driven.
        const auto info = (m_pool && item.mediaHandle && !isAdjustment)
            ? m_pool->getInfo(item.mediaHandle) : nullptr;
        if (isAdjustment) {
            treeItem->setText(2, "");
            treeItem->setText(3, "");
            treeItem->setText(4, "");
            treeItem->setText(5, "");
            m_listWidget->addTopLevelItem(treeItem);
            continue;
        }


        fillMetadataColumns(treeItem, item, info.get());

        m_listWidget->addTopLevelItem(treeItem);
    }

    if (!savedFolders.empty())
        restoreBinFolders(savedFolders);

    applyListSearch();

    bool empty = (m_grid->items().empty() && m_listWidget->topLevelItemCount() == 0);
    if (m_emptyLabel) m_emptyLabel->setVisible(empty && m_listView);

    // Re-enable itemChanged signals after rebuild
    m_listWidget->blockSignals(false);

    // The tree is now full/unflattened; rebuildFullTree() may read it live.
    m_listViewFocused = false;
}

// -----------------------------------------------------------------------------
//  Icon view — Explorer-style bin navigation
// -----------------------------------------------------------------------------

void ProjectBin::syncIconView()
{
    // Update breadcrumb label
    QString crumb = "Project";
    for (const auto& seg : m_iconBinPath)
        crumb += QStringLiteral("  \u203A  ") + seg;  // ›
    m_breadcrumbLabel->setText(crumb);

    // -- Find the target container in the QTreeWidget --------------------
    // Walk m_iconBinPath to locate the parent QTreeWidgetItem (nullptr = root).
    QTreeWidgetItem* container = nullptr;
    for (const auto& seg : m_iconBinPath) {
        int count = container ? container->childCount()
                              : m_listWidget->topLevelItemCount();
        bool found = false;
        for (int i = 0; i < count; ++i) {
            auto* child = container ? container->child(i)
                                    : m_listWidget->topLevelItem(i);
            if (child->data(0, Qt::UserRole + 2).toBool() && child->text(0) == seg) {
                container = child;
                found = true;
                break;
            }
        }
        if (!found) {
            // Bin path segment not found — reset to root
            m_iconBinPath.clear();
            m_breadcrumbLabel->setText("Project");
            container = nullptr;
            break;
        }
    }

    // -- Collect children at the current level ---------------------------
    int childCount = container ? container->childCount()
                               : m_listWidget->topLevelItemCount();

    // Track direct children by per-instance ID. Paths are not identities:
    // two independent bin items may intentionally reference the same file.
    std::set<uint64_t> visibleItemIds;
    std::set<std::string> legacyVisiblePaths;
    // Collect bin names at this level
    std::vector<QString> binNames;

    for (int i = 0; i < childCount; ++i) {
        auto* child = container ? container->child(i)
                                : m_listWidget->topLevelItem(i);
        if (child->data(0, Qt::UserRole + 2).toBool()) {
            // It's a bin/folder
            binNames.push_back(child->text(0));
        } else {
            // It's a media item or sequence
            QString fp = child->data(0, Qt::UserRole).toString();
            if (!fp.isEmpty()) {
                const uint64_t id =
                    child->data(0, kBinItemIdRole).toULongLong();
                if (id)
                    visibleItemIds.insert(id);
                else
                    legacyVisiblePaths.insert(fp.toStdString());
            }
        }
    }

    // -- Remove old synthetic items (folders + sequences) from the grid ---
    auto& items = m_grid->mutableItems();
    items.erase(std::remove_if(items.begin(), items.end(),
        [](const ThumbnailItem& it) { return it.isFolder; }), items.end());

    // -- Add folder items for bins at this level (at the front) ----------
    for (auto it = binNames.rbegin(); it != binNames.rend(); ++it) {
        ThumbnailItem fi;
        fi.isFolder = true;
        fi.folderName = *it;
        fi.displayName = *it;
        fi.visible = true;
        fi.type = MediaType::Unknown;
        items.insert(items.begin(), std::move(fi));
    }

    // Synthetic icons share folder rendering. Names and label colors are
    // editable and cannot identify a sequence for an open or menu action.
    auto pos = items.begin() + static_cast<ptrdiff_t>(binNames.size());
    for (int i = 0; m_project && i < childCount; ++i) {
        auto* child = container ? container->child(i) : m_listWidget->topLevelItem(i);
        if (!child->data(0, Qt::UserRole + 3).toBool()) continue;
        const auto index = child->data(0, Qt::UserRole + 4).toULongLong();
        const auto* timeline = m_project->sequence(index);
        if (!timeline) continue;
        ThumbnailItem icon;
        icon.isFolder = true;
        icon.folderName = icon.displayName = child->text(0);
        icon.sequenceId = timeline->id();
        icon.labelColor = 0xFF6666CC;
        pos = items.insert(pos, std::move(icon)) + 1;
    }

    // -- Set visibility on media items -----------------------------------
    for (auto& item : items) {
        if (item.isFolder) continue;
        item.visible = item.itemId
            ? visibleItemIds.count(item.itemId) > 0
            : legacyVisiblePaths.count(pathToUtf8(item.filePath)) > 0;
    }

    // Natural-sort the grid (folders, then sequences, then media — each
    // ordered "1, 2, 10") so the icon view matches the details tree.
    m_grid->sortItems();

    m_grid->clearSelection();
    m_grid->loadVisibleThumbnails();
    // Force relayout + repaint
    m_grid->setZoom(m_grid->zoom());
}

void ProjectBin::refreshSequences()
{
    // Rebuild from the whole hierarchy even when this tab shows a sub-bin.
    rebuildFullTree();
    syncIconView();
    if (m_listView && !m_iconBinPath.isEmpty()) focusListViewOnBin();
}


} // namespace rt
