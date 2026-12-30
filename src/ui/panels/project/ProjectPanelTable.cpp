/*
 * ProjectPanelTable.cpp — table rebuild, selection, action button state,
 * and responsive layout extracted from ProjectPanel.cpp.
 */

#include "panels/project/ProjectPanel.h"

#include "Theme.h"

#include <QFont>
#include <QGraphicsOpacityEffect>
#include <QHeaderView>
#include <QDir>
#include <QPushButton>
#include <QScrollBar>
#include <QScopedValueRollback>
#include <QTableWidget>
#include <QWidget>

#include <algorithm>

namespace rt {

// External helpers defined in ProjectPanelHelpers.cpp
QString formatFileSize(qint64 bytes);
QString formatDate(const QDateTime& dt);
QWidget* createProjectThumb(const ProjectInfo& info, QWidget* parent,
                             ProjectPanel* panel, QSize size);

// =============================================================================
// Table rebuild (filter + sort + populate)
// =============================================================================

void ProjectPanel::rebuildTable()
{
    const QString prevSelected = selectedProjectFilePath();
    int prevScroll = m_projectTable->verticalScrollBar()
                         ? m_projectTable->verticalScrollBar()->value()
                         : 0;

    m_projectTable->setRowCount(0);

    QVector<ProjectInfo> filtered;
    for (const auto& p : m_allProjects) {
        if (m_searchFilter.isEmpty()
            || p.name.contains(m_searchFilter, Qt::CaseInsensitive))
            filtered.append(p);
    }

    switch (m_sortMode) {
    case 0: std::sort(filtered.begin(), filtered.end(),
                [](const ProjectInfo& a, const ProjectInfo& b)
                { return a.lastModified > b.lastModified; }); break;
    case 1: std::sort(filtered.begin(), filtered.end(),
                [](const ProjectInfo& a, const ProjectInfo& b)
                { return a.lastModified < b.lastModified; }); break;
    case 2: std::sort(filtered.begin(), filtered.end(),
                [](const ProjectInfo& a, const ProjectInfo& b)
                { return a.name.compare(b.name, Qt::CaseInsensitive) < 0; }); break;
    case 3: std::sort(filtered.begin(), filtered.end(),
                [](const ProjectInfo& a, const ProjectInfo& b)
                { return a.name.compare(b.name, Qt::CaseInsensitive) > 0; }); break;
    }

    bool empty = filtered.isEmpty() && m_searchFilter.isEmpty()
                 && m_allProjects.isEmpty();
    m_projectTable->setVisible(!empty);
    m_emptyStateWidget->setVisible(empty);

    if (filtered.isEmpty()) return;

    const auto& c = Theme::colors();
    QFont nameFont("Segoe UI");
    nameFont.setPixelSize(projectPixels(18));
    nameFont.setWeight(QFont::DemiBold);
    QFont dataFont("Segoe UI");
    dataFont.setPixelSize(projectPixels(15));

    m_projectTable->setRowCount(filtered.size());

    for (int row = 0; row < filtered.size(); ++row) {
        const auto& info = filtered[row];

        m_projectTable->setCellWidget(row, 0,
            createProjectThumb(info, m_projectTable, this, {projectPixels(160), projectPixels(90)}));

        QString display = info.name;
        if (info.isCurrent)
            display += QStringLiteral("  \u25CF CURRENT");
        auto* nameItem = new QTableWidgetItem(QStringLiteral("   ") + display);
        nameItem->setData(Qt::UserRole, info.name);
        nameItem->setData(Qt::UserRole + 1, info.filePath);
        nameItem->setData(Qt::UserRole + 2, info.show);
        nameItem->setData(Qt::UserRole + 3, info.isExternal);
        nameItem->setData(Qt::UserRole + 4, info.isFlat);
        nameItem->setToolTip(QDir::toNativeSeparators(info.filePath));
        nameItem->setFont(nameFont);
        if (info.isCurrent)
            nameItem->setForeground(c.accent);
        m_projectTable->setItem(row, 1, nameItem);

        auto addDetail = [&](int column, const QString& value) {
            auto* item = new QTableWidgetItem(value);
            item->setTextAlignment(Qt::AlignCenter);
            item->setFont(dataFont);
            item->setForeground(c.textSecondary);
            m_projectTable->setItem(row, column, item);
        };
        addDetail(2, QStringLiteral("%1\u00D7%2").arg(info.resW).arg(info.resH));
        addDetail(3, QString::number(info.fps, 'g', 4));
        addDetail(4, formatFileSize(info.fileSize));
        addDetail(5, formatDate(info.lastModified));

        if (info.isCurrent) {
            for (int col = 0; col < 6; ++col) {
                if (auto* it = m_projectTable->item(row, col))
                    it->setBackground(c.accentSubtle);
            }
        }

        if (!prevSelected.isEmpty() && info.filePath == prevSelected)
            m_projectTable->selectRow(row);
    }

    if (auto* sb = m_projectTable->verticalScrollBar())
        sb->setValue(prevScroll);
}

void ProjectPanel::refreshThumbnail(const QString& projectFile)
{
    // Just this cell: rebuildTable() reads the picture of every project.
    const auto info = std::find_if(m_allProjects.cbegin(), m_allProjects.cend(), [&](const auto& p) {
        return p.filePath.compare(projectFile, Qt::CaseInsensitive) == 0;
    });
    if (info == m_allProjects.cend()) return;
    for (int row = 0; row < m_projectTable->rowCount(); ++row) {
        const auto* item = m_projectTable->item(row, 1);
        if (item && item->data(Qt::UserRole + 1).toString() == info->filePath)
            m_projectTable->setCellWidget(row, 0,
                createProjectThumb(*info, m_projectTable, this, {projectPixels(160), projectPixels(90)}));
    }
    if (m_sidePanelMode == SidePanelMode::Open) populateOpenList();
}

// =============================================================================
// Selection helpers
// =============================================================================

QString ProjectPanel::selectedProjectName() const
{
    auto items = m_projectTable->selectedItems();
    if (items.isEmpty()) return {};
    int row = items.first()->row();
    auto* nameItem = m_projectTable->item(row, 1);
    return nameItem ? nameItem->data(Qt::UserRole).toString() : QString();
}

QString ProjectPanel::selectedProjectFilePath() const
{
    const auto items = m_projectTable->selectedItems();
    if (items.isEmpty()) return {};
    const auto* item = m_projectTable->item(items.first()->row(), 1);
    return item ? item->data(Qt::UserRole + 1).toString() : QString();
}

// =============================================================================
// Action button state
// =============================================================================

void ProjectPanel::updateActionButtons()
{
    bool hasSelection = !selectedProjectName().isEmpty();
    const auto* selected = hasSelection
        ? m_projectTable->item(m_projectTable->selectedItems().first()->row(), 1) : nullptr;
    m_deleteActionBtn->setText(selected && selected->data(Qt::UserRole + 3).toBool()
                                   ? tr("Remove from List") : tr("Move to Recovery"));
    m_openActionBtn->setEnabled(hasSelection);
    m_dupeActionBtn->setEnabled(hasSelection);
    m_renameActionBtn->setEnabled(hasSelection);
    m_deleteActionBtn->setEnabled(hasSelection);

    const qreal opacity = hasSelection ? 1.0 : 0.4;
    for (auto* btn : {m_openActionBtn, m_dupeActionBtn,
                      m_renameActionBtn, m_deleteActionBtn}) {
        auto* effect = new QGraphicsOpacityEffect(btn);
        effect->setOpacity(opacity);
        btn->setGraphicsEffect(effect);
    }
}

// =============================================================================
// Project column widths
// =============================================================================

void ProjectPanel::applyProjectColumnWidths()
{
    // Keep the original manual measurements across zoom changes. In particular,
    // rounding or hitting the minimum width must not change the next zoom level.
    QScopedValueRollback<bool> applying(m_applyingColumnWidths, true);
    constexpr int defaults[] = {178, 290, 162, 82, 108, 202};
    auto* header = m_projectTable->horizontalHeader();
    for (int col = 0; col < m_projectTable->columnCount(); ++col) {
        const double width = m_projectColumnWidths.value(QString::number(col), defaults[col]).toDouble();
        header->resizeSection(col, qMax(header->minimumSectionSize(), qRound(width * m_projectZoom / 100.0)));
    }
}

} // namespace rt
