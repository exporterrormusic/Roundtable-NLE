/*
 * MainWindowProject.cpp — Project lifecycle coordinator.
 *
 * Thin coordinator after extracting setCurrentProject → MainWindowProjectSet.cpp,
 * CRUD handlers → MainWindowProjectHandlers.cpp, and SRT/misc →
 * MainWindowProjectMisc.cpp.
 *
 * Contains: projectsDirectory(), checkUnsavedChanges(), refreshProjectsList().
 *
 * Sub-files (all in src/ui/):
 *   MainWindowProjectSet.cpp       — setCurrentProject()
 *   MainWindowProjectHandlers.cpp  — all on* CRUD handlers (create, open,
 *                                     delete, rename, duplicate, save, etc.)
 *   MainWindowProjectMisc.cpp      — SRT import/export, captureProjectThumbnail()
 */

#include "ProjectController.h"
#include "LibraryFiles.h"
#include <QStandardPaths>
#include "MainWindow.h"

#include "panels/audio/AudioSync.h"
#include "panels/project/ProjectPanel.h"
#include "panels/project/ProjectBin.h"
#include "panels/timeline/TimelineWorkspace.h"

#include "QtHelpers.h"
#include "playback/MediaPool.h"
#include "playback/PlaybackController.h"
#include "timeline/Timeline.h"

#include "project/Project.h"
#include "project/ProjectSerializer.h"

#include "Settings.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <QScopedValueRollback>
#include <QSet>
#include <QStatusBar>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>


namespace rt {

ProjectController::~ProjectController()
{
    m_recoveryWriter.stop();
    m_projectLoadGeneration.fetch_add(1, std::memory_order_acq_rel);
    for (auto& task : m_projectLoadTasks)
        task.worker.requestStop();
    for (auto& task : m_projectLoadTasks)
        task.worker.stop();
}

// ═════════════════════════════════════════════════════════════════════════════
// Project management helpers
// ═════════════════════════════════════════════════════════════════════════════

QString ProjectController::projectsDirectory() const
{
    // F14: Check for user-configured projects directory
    auto settings = rt::appSettings();
    QString customDir = settings.value("ProjectsDirectory").toString();
    if (!customDir.isEmpty())
        return QDir(customDir).absolutePath();

    // Use a "projects" folder next to the executable
    QString appDir = QCoreApplication::applicationDirPath();
    QDir dir(appDir);
    // Walk up from bin/Release to the workspace root
    // (exe is at build/bin/Release/roundtable.exe)
    // Try to find a "projects" folder by walking up
    for (int i = 0; i < 5; ++i) {
        if (dir.exists("projects")) {
            return dir.absoluteFilePath("projects");
        }
        dir.cdUp();
    }
    // Directory discovery must never create or truncate a probe file.
    if (QFileInfo(appDir).isWritable()) return appDir + "/projects";
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/projects";
}

bool ProjectController::checkUnsavedChanges()
{
    // Native dialogs run nested event loops. A second close or update must
    // never interpret the pending decision as authorization to replace work.
    if (m_saving || m_checkingUnsaved) return false;
    QScopedValueRollback<bool> checking(m_checkingUnsaved, true);
    auto* project = ensureAudioProject();
    if (!project) return true;
    const auto sessions = project->audioSessions();
    if (!project->isModified() && (!sessions || !sessions->hasUnsavedChanges()))
        return true;

    const auto reply = m_saveServices.askUnsaved ? m_saveServices.askUnsaved()
        : QMessageBox::question(m_mw, tr("Unsaved Changes"),
            tr("Project '%1' has unsaved changes.\n\nDo you want to save before continuing?")
                .arg(QString::fromStdString(project->name())),
            QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel,
            QMessageBox::Save);
    if (project != m_mw->currentProject()) return false;
    if (reply == QMessageBox::Discard) return true;
    return reply == QMessageBox::Save && saveAndReport(SaveMode::Save);
}

void ProjectController::refreshProjectsList()
{
    if (!m_mw->projectPanel()) return;

    const QString root = projectsDirectory();
    const QDir dir(root);
    auto settings = rt::appSettings();
    QFileInfoList entries;
    QSet<QString> seen;
    auto append = [&](const QFileInfo& fi, bool fromLibrary) {
        if (!fi.isFile() || fi.suffix().compare("rtp", Qt::CaseInsensitive) != 0) return;
        const QString path = fi.absoluteFilePath();
        if (fromLibrary && !library::isManagedProject(root, path)) return;
#if !defined(ROUNDTABLE_DEBUG) && !defined(ROUNDTABLE_DEV_BUILD)
        if (QFileInfo::exists(fi.absolutePath() + "/_dev")) return;
#endif
        const auto key = library::identity(path);
        if (seen.contains(key)) return;
        seen.insert(key);
        entries.append(fi);
    };
    // Flat and nested projects coexist. Discovery has no migration side effects.
    auto scan = [&](const QDir& folder) {
        for (const auto& file : folder.entryInfoList({"*.rtp"}, QDir::Files | QDir::NoSymLinks))
            append(file, true);
    };
    scan(dir);
    for (const auto& sub : dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
        if (!library::isLinked(sub.absoluteFilePath()) &&
            sub.fileName().compare(".roundtable-recovery", Qt::CaseInsensitive) != 0)
            scan(QDir(sub.absoluteFilePath()));
    }
    const QStringList candidates = settings.value("RecentFiles").toStringList()
                                 + settings.value("ExternalProjects").toStringList();
    for (const auto& path : candidates) append(QFileInfo(path), false);

    // Sort by modification time (newest first)
    std::sort(entries.begin(), entries.end(),
              [](const QFileInfo& a, const QFileInfo& b) {
                  return a.lastModified() > b.lastModified();
              });

    // Build rich ProjectInfo structs
    QVector<ProjectInfo> projects;
    projects.reserve(entries.size());

    const auto* open = m_mw->currentProject();
    const QString current = open && !open->filePath().empty()
        ? library::identity(QFileInfo(open->filePath()).absoluteFilePath()) : QString();

    for (const auto& entry : entries) {
        ProjectInfo info;
        info.name         = entry.completeBaseName();
        info.filePath     = entry.absoluteFilePath();
        info.fileSize     = entry.size();
        info.lastModified = entry.lastModified();
        info.isCurrent    = library::identity(info.filePath) == current;
        info.isExternal   = !library::isManagedProject(root, info.filePath);
        info.isFlat       = !info.isExternal && entry.absoluteDir() == dir;

        // Read resolution/fps from the project header without
        // fully deserializing (P3: header-only metadata read).
        ProjectSerializer::Metadata meta;
        if (ProjectSerializer::readMetadata(
                entry.filesystemAbsoluteFilePath(), meta)) {
            info.resW = meta.resW;
            info.resH = meta.resH;
            info.fps  = meta.fps;
        }
        // For the currently-open project prefer the in-memory show (may be
        // assigned but not yet saved); otherwise read it from the file.
        if (info.isCurrent && m_mw->currentProject())
            info.show = QString::fromStdString(m_mw->currentProject()->show());
        else
            info.show = QString::fromStdString(ProjectSerializer::readProjectShow(
                entry.absoluteFilePath().toStdWString()));

        projects.append(info);
    }

    m_mw->projectPanel()->setProjects(projects);

    spdlog::info("Refreshed projects list: {} projects found", entries.size());
    m_mw->statusBar()->showMessage(
        QString("%1 project(s) found").arg(entries.size()), 3000);
}

// ═════════════════════════════════════════════════════════════════════════════

} // namespace rt
