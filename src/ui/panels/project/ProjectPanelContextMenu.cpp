/*
 * ProjectPanelContextMenu.cpp — context menus for the project table and
 * open list, extracted from ProjectPanel.cpp.
 */

#include "panels/project/ProjectPanel.h"

#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QInputDialog>
#include <QListWidget>
#include <QMenu>
#include <QTableWidget>

namespace rt {

void ProjectPanel::setKnownShows(const QStringList& shows)
{
    m_knownShows = shows;
}

// =============================================================================
// Project table context menu
// =============================================================================

void ProjectPanel::showContextMenu(const QPoint& pos)
{
    auto* item = m_projectTable->itemAt(pos);
    if (!item) return;
    int row = item->row();
    auto* nameItem = m_projectTable->item(row, 1);
    if (!nameItem) return;

    QString name   = nameItem->data(Qt::UserRole).toString();
    QString fpath = nameItem->data(Qt::UserRole + 1).toString();
    QString currentShow = nameItem->data(Qt::UserRole + 2).toString();

    QMenu menu(this);
    menu.addAction("Open", this,
                   [this, name, fpath]() { emit openProject(name, fpath); });
    menu.addSeparator();

    // ── Assign to Show submenu ──────────────────────────────────────────
    // The project's current show is shown checked (case-insensitive match).
    {
        QMenu* showMenu = menu.addMenu("Assign to Show");
        QAction* noneAct = showMenu->addAction("(None)", this, [this, name, fpath]() {
            emit assignProjectToShow(name, fpath, QString());
        });
        noneAct->setCheckable(true);
        noneAct->setChecked(currentShow.isEmpty());
        if (!m_knownShows.isEmpty())
            showMenu->addSeparator();
        for (const QString& sh : m_knownShows) {
            QAction* act = showMenu->addAction(sh, this, [this, name, fpath, sh]() {
                emit assignProjectToShow(name, fpath, sh);
            });
            act->setCheckable(true);
            act->setChecked(QString::compare(sh, currentShow, Qt::CaseInsensitive) == 0);
        }
    }
    menu.addSeparator();
    addProjectActions(menu, name, fpath, nameItem->data(Qt::UserRole + 3).toBool(),
                      nameItem->data(Qt::UserRole + 4).toBool());
    menu.exec(m_projectTable->viewport()->mapToGlobal(pos));
}

void ProjectPanel::promptRename(const QString& name, const QString& filePath)
{
    if (name.isEmpty() || filePath.isEmpty()) return;
    bool ok = false;
    const auto newName = QInputDialog::getText(this, tr("Rename Project"),
        tr("New name for %1").arg(QDir::toNativeSeparators(filePath)),
        QLineEdit::Normal, name, &ok).trimmed();
    if (ok && !newName.isEmpty() && newName != name)
        emit renameProject(name, newName, filePath);
}

void ProjectPanel::addProjectActions(QMenu& menu, const QString& name, const QString& path,
                                     bool external, bool flat)
{
    menu.addAction(tr("Rename..."), this, [this, name, path] { promptRename(name, path); });
    menu.addAction(tr("Duplicate..."), this,
                   [this, name, path] { emit duplicateProject(name, path); });
    if (flat && !external)
        menu.addAction(tr("Move to Project Folder…"), this,
                       [this, path] { emit moveProjectToFolder(path); });
    menu.addSeparator();
    menu.addAction(tr("Show in Explorer"), this,
                   [this, name, path] { emit revealInExplorer(name, path); });
    menu.addAction(tr("Set Thumbnail..."), this,
                   [this, name, path] { setThumbnailForProject(name, path); });
    auto* remove = menu.addAction(tr("Remove Thumbnail"), this,
                   [this, name, path] { removeThumbnailForProject(name, path); });
    remove->setEnabled(isProjectThumbnail(thumbnailPathForProject(name, path)));
    menu.addAction(tr("Export..."), this, [this, name, path] {
        const auto destination = QFileDialog::getSaveFileName(
            this, tr("Export Project"), name + ".rtp", tr("ROUNDTABLE Projects (*.rtp)"));
        if (!destination.isEmpty())
            emit exportProject(name, destination, path);
    });
    menu.addSeparator();
    menu.addAction(external ? tr("Remove from List") : tr("Move to Recovery"), this,
                   [this, name, path] { emit deleteProject(name, path); });
}

void ProjectPanel::showOpenListContextMenu(const QPoint& pos)
{
    auto* item = m_openList->itemAt(pos);
    if (!item) return;
    const auto path = item->data(Qt::UserRole).toString();
    if (path.isEmpty()) return;

    QMenu menu(this);
    menu.addAction(tr("Open"), this, [this, path] {
        hideSidePanel();
        emit openFilePath(path);
    });
    menu.addSeparator();
    addProjectActions(menu, item->data(Qt::UserRole + 1).toString(), path,
                      item->data(Qt::UserRole + 3).toBool(), item->data(Qt::UserRole + 4).toBool());
    menu.exec(m_openList->viewport()->mapToGlobal(pos));
}

} // namespace rt
