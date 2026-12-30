/*
 * MainWindowProjectHandlers.cpp — Project CRUD handlers extracted from
 * MainWindowProject.cpp.
 *
 * Contains: onCreateProjectFromPanel, onOpenProjectFromPanel,
 * onDeleteProjectFromPanel, onRenameProjectFromPanel,
 * onDuplicateProjectFromPanel, onRevealProjectInExplorer,
 * onNewProjectForMedia, onOpenRecentProjectFromPanel,
 * onExportProject, onNewProject,
 * onOpenProject, onSaveProject, onSaveProjectAs.
 */

#include "QtHelpers.h"
#include "ProjectController.h"
#include "LibraryFiles.h"
#include "panels/library/LibraryImport.h"
#include <QDateTime>
#include "MainWindow.h"
#include "PathUtils.h"

#include "panels/audio/AudioSync.h"
#include "panels/project/ProjectPanel.h"
#include "panels/project/ProjectBin.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "panels/timeline/TimelinePanel.h"
#include "panels/monitors/ProgramMonitor.h"
#include "panels/monitors/SourceMonitor.h"
#include "panels/export/ExportPanel.h"
#include "panels/properties/PropertiesPanel.h"
#include "panels/effects/EffectControlsPanel.h"
#include "panels/effects/EffectsPanel.h"
#include "panels/library/LibraryPanel.h"
#include "panels/characters/CharactersPanel.h"

#include "command/CommandStack.h"
#include "audio/AudioEngine.h"
#include "playback/MediaPool.h"
#include "playback/PlaybackController.h"
#include "playback/PlaybackScheduler.h"
#include "timeline/Timeline.h"

#include "project/Project.h"
#include "project/ProjectSaveState.h"
#include "project/ProjectSerializer.h"
#include "SrtIO.h"

#include "Settings.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QStatusBar>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <thread>

namespace rt {

// ═════════════════════════════════════════════════════════════════════════════
// Async project load primitive
// ═════════════════════════════════════════════════════════════════════════════

// Parse the .rtp on a worker thread (the heavy, UI-thread-freezing part —
// see ProjectSerializer::load), then hand the freshly-built Project back to
// `continuation` on the UI thread.  A freshly-loaded Project is not yet wired
// to the MediaPool, timeline, or any widget, so parsing it off-thread is safe;
// every step that touches those (setCurrentProject) stays on the UI thread in
// the continuation.  The full-window input lock is engaged for the duration so
// the user can't interact with the old/half-wired project mid-load.
void ProjectController::beginAsyncProjectLoad(
    const std::filesystem::path& path,
    const QString& busyMessage,
    std::function<void(std::unique_ptr<Project>)> continuation)
{
    m_mw->engageLoadingOverlay(busyMessage);

    // Supersede earlier parses without synchronously waiting on the UI thread.
    // Completed jobs are cheap to reap; any still-running jobs remain owned and
    // are joined by the controller destructor before MainWindow goes away.
    const uint64_t generation =
        m_projectLoadGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
    for (auto& task : m_projectLoadTasks)
        task.worker.requestStop();
    std::erase_if(m_projectLoadTasks, [](const ProjectLoadTask& task) {
        return task.finished->load(std::memory_order_acquire);
    });

    std::filesystem::path p = path;  // owned copy for the worker thread
    // shared_ptr keeps the move-only-payload continuation alive across the
    // thread hop while staying copyable for QMetaObject::invokeMethod.
    auto cont = std::make_shared<std::function<void(std::unique_ptr<Project>)>>(
        std::move(continuation));

    auto finished = std::make_shared<std::atomic<bool>>(false);
    ProjectLoadTask task;
    task.finished = finished;
    task.worker.start("Project load",
        [this, p, cont, finished, generation](std::stop_token stop) {
            std::unique_ptr<Project> loaded;
            try {
                if (!stop.stop_requested()) {
                    ProjectSerializer serializer;
                    loaded = serializer.load(p);
                }
            } catch (const std::exception& e) {
                spdlog::error("Project load failed for '{}': {}",
                              pathToUtf8(p), e.what());
            } catch (...) {
                spdlog::error("Project load failed for '{}' with an unknown error",
                              pathToUtf8(p));
            }

            if (!stop.stop_requested()) {
                // A shared move slot keeps a loaded Project owned even when Qt
                // drops the queued call because its receiver was destroyed.
                auto result = std::make_shared<std::unique_ptr<Project>>(
                    std::move(loaded));
                QMetaObject::invokeMethod(this,
                    [this, result, cont, generation]() mutable {
                        if (generation != m_projectLoadGeneration.load(
                                std::memory_order_acquire)
                            || m_mw->isDestroying()) {
                            return;
                        }
                        (*cont)(std::move(*result));
                    },
                    Qt::QueuedConnection);
            }
            finished->store(true, std::memory_order_release);
        });
    m_projectLoadTasks.push_back(std::move(task));
}

// Common tail for the async open paths: drop the input lock now, or keep the
// overlay up until the background media warmup finishes (whichever applies).
// Centralized so every entry point releases the lock identically.
void ProjectController::releaseOpenLock()
{
    if (m_mw->timelineWorkspace() && m_mw->timelineWorkspace()->isBackgroundWarmupActive()) {
        // Overlay stays up; backgroundWarmupFinished() drops it once the
        // timeline's media is warm and safe to interact with.
        m_mw->showBusyIndicator(tr("Loading media…"));
        m_mw->setLoadingOverlayText(tr("Loading media…"));
    } else {
        m_mw->disengageLoadingOverlay();
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// Project CRUD — panel-backed operations
// ═════════════════════════════════════════════════════════════════════════════

void ProjectController::onCreateProjectFromPanel(const QString& name, uint32_t resW, uint32_t resH,
                                          double fps, const QString& saveDir)
{
    if (!library::validLeaf(name)) {
        QMessageBox::warning(m_mw, tr("New Project"), tr("Choose a valid project name."));
        return;
    }
    if (!checkUnsavedChanges()) return;

    spdlog::info("Creating project: {} ({}x{} @ {} fps)",
                 name.toStdString(), resW, resH, fps);

    // Create the project object
    auto project = Project::createNew(name.toStdString());

    // Apply the user's settings to the first sequence + the default template
    // (so later "New Sequence" defaults inherit this choice).
    project->settings().setResolution(resW, resH);
    project->settings().setFrameRate(fps);
    project->defaultSettings().setResolution(resW, resH);
    project->defaultSettings().setFrameRate(fps);

    // Save it to disk — each project gets its own subfolder
    QString projDir = saveDir.isEmpty() ? projectsDirectory() : saveDir;
    QString projectFolder = projDir + "/" + name;
    QDir projectDir(projectFolder);
    if (!library::safeAssetPath(projDir, projectFolder + "/" + name + ".rtp") ||
        (!projectDir.exists() && !projectDir.mkpath("."))) {
        spdlog::error("Failed to create project folder: {}",
                      projectFolder.toStdString());
        QMessageBox::warning(m_mw, "Error",
            QString("Failed to create project folder.\n"
                    "The save location may be read-only or the path invalid:\n%1")
                .arg(projDir));
        return;
    }
    // Use wide-string conversion to preserve Unicode characters on Windows
    std::filesystem::path path =
        (projectFolder + "/" + name + ".rtp").toStdWString();
    project->setFilePath(path);

    ProjectSerializer serializer;
    if (serializer.saveNew(*project, path)) {
        spdlog::info("Project saved to: {}", pathToUtf8(path));
        setCurrentProject(std::move(project));
        // Reset the Timeline dock layout to the canonical default
        // (loads the "USE_AS_DEFAULT" workspace preset from QSettings)
        // so new projects start with the correct panel arrangement.
        if (!m_mw->dualMonitorWorkspaceActive() && m_mw->timelineWorkspace())
            m_mw->timelineWorkspace()->resetToDefaultDockLayout();
        addToRecentFiles(QString::fromStdString(pathToUtf8(path)));
        refreshProjectsList();
        if (m_mw->projectPanel()) m_mw->projectPanel()->finishProjectCreation(saveDir);
        m_mw->statusBar()->showMessage(
            QString("Project '%1' created").arg(name), 3000);
    } else {
        spdlog::error("Failed to save new project: {}", pathToUtf8(path));
        QMessageBox::warning(m_mw, "Error",
            QFileInfo::exists(QString::fromStdWString(path.wstring()))
                ? tr("A project named '%1' already exists here. Choose a different name.").arg(name)
                : tr("Could not create '%1'. Check permissions and free space in:\n%2")
                      .arg(name, projDir));
    }
}

void ProjectController::onOpenProjectFromPanel(const QString& selectedName, const QString& selectedPath)
{
    // A successful Save As can rebuild the card list while the guard runs.
    const QString name = selectedName;
    QString filePath = selectedPath;
    if (filePath.isEmpty() && m_mw->projectPanel())
        filePath = m_mw->projectPanel()->projectFilePath(name);
    if (filePath.isEmpty())
        filePath = projectsDirectory() + "/" + name + "/" + name + ".rtp";
    if (!checkUnsavedChanges()) return;

    spdlog::info("=== OPEN PROJECT START: {} ===", name.toStdString());
    auto t0 = std::chrono::steady_clock::now();

    // Save state of current project before opening new one.  This runs on the
    // UI thread up-front, while the old project is still fully wired — the
    // input lock (engaged inside beginAsyncProjectLoad) prevents the user from
    // touching it during the off-thread parse that follows.
    if (m_mw->currentProject()) {
        // Save which page was active — but NOT if we're on the Projects page,
        // because we're here specifically to switch projects.  Saving 0 (Projects)
        // would cause the next open to stay on the Projects tab.
        Page curPage = m_mw->currentPage();
        if (curPage != Page::Projects) {
            auto settings = rt::appSettings();
            settings.setValue("Project/" + QString::fromStdString(m_mw->currentProject()->name()) + "/activePage",
                              static_cast<int>(curPage));
        }
    }

    std::filesystem::path path = filePath.toStdWString();

    spdlog::info("OPEN: dispatching async load for {}", pathToUtf8(path));
    beginAsyncProjectLoad(path, tr("Opening project…"),
        [this, name, path, t0](std::unique_ptr<Project> project) {
            if (!project) {
                m_mw->disengageLoadingOverlay();
                spdlog::error("Failed to load project: {}", pathToUtf8(path));
                QMessageBox::warning(m_mw, "Error",
                    QString("Failed to open project '%1'").arg(name));
                return;
            }

            // Normalize display name to the selected project entry.
            if (project->name() != name.toStdString())
                project->setName(name.toStdString());
            project->setFilePath(path);

            if (!setCurrentProject(std::move(project), name)) return;

            spdlog::info("OPEN: calling restoreWorkspace");
            // Prefer the project's own saved layout; fall back to the last
            // session snapshot.  If neither exists (new project / fresh
            // install), resetToDefaultDockLayout() loads the user's
            // "USE_AS_DEFAULT" workspace preset from QSettings.
            if (!m_mw->restoreWorkspace("project/" + name)
                && !m_mw->restoreWorkspace("last_session")) {
                spdlog::info("OPEN: no saved workspace — resetting to default layout");
                if (!m_mw->dualMonitorWorkspaceActive() && m_mw->timelineWorkspace())
                    m_mw->timelineWorkspace()->resetToDefaultDockLayout();
            }

            // Stay on the current tab (Projects) instead of restoring the
            // last active page for this project.
            m_mw->setCurrentPage(Page::Projects);

            auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            spdlog::info("=== OPEN PROJECT COMPLETE: {} total ms ===", dt);

            addToRecentFiles(QString::fromStdString(pathToUtf8(path)));
            m_mw->statusBar()->showMessage(QString("Opened '%1'").arg(name), 3000);

            // Release the input lock — or keep the overlay up until the
            // background media warmup finishes if it's still running.
            releaseOpenLock();
        });
}

void ProjectController::onDeleteProjectFromPanel(const QString& selectedName, const QString& selectedPath)
{
    if (selectedPath.isEmpty() || m_saving || m_checkingUnsaved) return;
    const QString name = selectedName;
    const QString file = QFileInfo(selectedPath).absoluteFilePath();
    const QString root = projectsDirectory();
    const QString display = QDir::toNativeSeparators(file);
    if (!library::isManagedProject(root, file)) {
        if (QMessageBox::question(m_mw, tr("Remove Project from List"),
                tr("Remove '%1' from the list? The file stays at\n%2").arg(name, display),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes) {
            unpinExternalProject(file);
            refreshProjectsList();
        }
        return;
    }

    const auto isCurrent = [&] {
        const auto* current = m_mw->currentProject();
        return current && !current->filePath().empty() &&
               library::identity(QFileInfo(current->filePath()).absoluteFilePath()) == library::identity(file);
    };
    const auto* open = m_mw->currentProject();
    const bool closing = isCurrent();
    auto digest = library::projectDigest(file);
    if (digest.isEmpty()) {
        QMessageBox::warning(m_mw, tr("Move to Recovery"), tr("Cannot read %1.").arg(display));
        return;
    }
    if (QMessageBox::question(m_mw, tr("Move to Recovery"),
            tr("Move this project file to recovery?\n\n%1\n\nMedia, backups, thumbnails and all other "
               "files stay where they are. Use Restore from Recovery to bring this file back.").arg(display),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) return;
    if (open != m_mw->currentProject() || closing != isCurrent() || projectsDirectory() != root) return;
    if (closing) {
        if (digest != library::projectDigest(file)) {
            QMessageBox::warning(m_mw, tr("Move to Recovery"), tr("The project changed. Refresh and try again."));
            return;
        }
        if (!checkUnsavedChanges() || !isCurrent() || open != m_mw->currentProject()) return;
        // Choosing Save in the unsaved-changes guard can replace this file.
        if (!open->isModified() && (!open->audioSessions() || !open->audioSessions()->hasUnsavedChanges()))
            digest = library::projectDigest(file);
    }
    const QString error = library::archiveProject(root, file, digest);
    if (!error.isEmpty()) {
        QMessageBox::warning(m_mw, tr("Move to Recovery"), error);
        return;
    }
    // Keep every observer and the live project intact until the move commits.
    if (closing) {
        // 1. Stop audio playback / transport
        if (m_mw->playbackController() && m_mw->playbackController()->isPlaying())
            m_mw->playbackController()->stop();

        // 2. Stop the async composite pipeline (FrameProducer thread)
        if (m_mw->timelineWorkspace()) {
            if (auto* pm = m_mw->timelineWorkspace()->programMonitor()) {
                pm->stopPolling();
                if (auto* pl = pm->pipeline())
                    pl->stop();
            }
        }
        if (m_mw->timelineWorkspace()) {
            if (auto* sm = m_mw->timelineWorkspace()->sourceMonitor()) {
                if (auto* ctrl = sm->controller()) {
                    if (ctrl->isPlaying()) ctrl->stop();
                }
            }
        }

        // 3. Disconnect old timeline from all consumers so no subsystem
        //    accesses destroyed project data.
        if (m_mw->timelineWorkspace()) {
            if (auto* pm = m_mw->timelineWorkspace()->programMonitor())
                pm->setCompositeCallback(nullptr);
            m_mw->timelineWorkspace()->setTimeline(nullptr);
        }
        if (m_mw->playbackController())
            m_mw->playbackController()->setTimeline(nullptr);
        m_mw->setTimeline(nullptr);

        // 4. Release all media from the old project and clear the frame cache
        if (m_mw->exportPanel()) m_mw->exportPanel()->stopPreview();
        if (m_mw->mediaPool())
            m_mw->mediaPool()->closeAll();

        // 5. Reset per-project panels
        if (m_mw->audioSync())
            m_mw->audioSync()->resetForNewProject();

        // 6. Clear undo/redo history
        if (m_mw->commandStack())
            m_mw->commandStack()->clear();

        // 7. Clear export panel references
        if (m_mw->exportPanel()) {
            m_mw->exportPanel()->setTimeline(nullptr);
            m_mw->exportPanel()->setProject(nullptr);
        }

        // 8. Clear project bin items and project references so stale
        //    media items and sequences don't linger in the bin UI
        //    after project deletion.
        if (auto* bin = m_mw->projectBin()) {
            bin->clearAll();
            bin->setProject(nullptr);
        }

        // 9. Clear stale clip / project references from detail panels
        //    that may still point into the about-to-be-destroyed project.
        if (m_mw->timelineWorkspace()) {
            m_mw->timelineWorkspace()->setProject(nullptr);
            if (auto* props = m_mw->timelineWorkspace()->propertiesPanel())
                props->clearClip();
            if (auto* ecp = m_mw->timelineWorkspace()->effectControlsPanel())
                ecp->clearClip();
            if (auto* eff = m_mw->timelineWorkspace()->effectsPanel())
                eff->setClip(nullptr, nullptr);
            if (auto* sm = m_mw->timelineWorkspace()->sourceMonitor())
                sm->clearClip();
            if (auto* lib = m_mw->timelineWorkspace()->libraryPanel())
                lib->refresh();
            if (auto* chars = m_mw->timelineWorkspace()->charactersPanel())
                chars->refresh();
        }

        // 10. Update UI state
        if (m_mw->projectPanel())
            m_mw->projectPanel()->setCurrentProjectName({});
        if (auto* bin = m_mw->projectBin())
            bin->setProjectName({});
        m_mw->setWindowTitle(QString("ROUNDTABLE NLE %1").arg(ROUNDTABLE_VERSION));

        // 11. Now safe to destroy the old project
        m_mw->adoptCurrentProject(nullptr);
    }
    unpinExternalProject(file);
    refreshProjectsList();
    m_mw->statusBar()->showMessage(tr("Moved '%1' to recovery.").arg(name), 5000);
}

void ProjectController::onRestoreProject()
{
    const QString root = projectsDirectory();
    const auto entries = library::archivedProjects(root);
    if (entries.isEmpty()) {
        QMessageBox::information(m_mw, tr("Restore from Recovery"),
            tr("No recoverable projects were found in %1.").arg(QDir::toNativeSeparators(root)));
        return;
    }
    QStringList options;
    for (const auto& entry : entries) {
        const QString date = QDateTime::fromString(entry.created, Qt::ISODateWithMs)
            .toLocalTime().toString("yyyy-MM-dd HH:mm:ss");
        options << tr("%1  |  %2  |  %3  [%4]").arg(
            QDir(root).relativeFilePath(entry.original), date,
            entry.action == "move" ? tr("Before move") : tr("Removed"), entry.id);
    }
    bool ok = false;
    const auto choice = QInputDialog::getItem(m_mw, tr("Restore from Recovery"),
        tr("Select a project to restore to its original location."), options, 0, false, &ok);
    const auto index = options.indexOf(choice);
    if (!ok || index < 0) return;
    const auto& entry = entries.at(index);
    if (QMessageBox::question(m_mw, tr("Restore from Recovery"),
            tr("Restore the project to this path?\n\n%1\n\nExisting files will be kept.")
                .arg(QDir::toNativeSeparators(entry.original)),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes) return;
    const auto error = library::restoreProject(root, entry);
    if (!error.isEmpty()) {
        QMessageBox::warning(m_mw, tr("Restore from Recovery"), error);
        return;
    }
    refreshProjectsList();
    m_mw->statusBar()->showMessage(tr("Restored %1").arg(entry.original), 5000);
}

void ProjectController::onMoveProjectToFolder(const QString& selectedPath)
{
    const QString root = projectsDirectory();
    const QString file = selectedPath;
    const QFileInfo fi(file);
    if (m_saving || m_checkingUnsaved || !library::isManagedProject(root, file) ||
        fi.absoluteDir() != QDir(root)) return;
    const auto destination = QDir(root).absoluteFilePath(fi.completeBaseName() + "/" + fi.fileName());
    const auto digest = library::projectDigest(file);
    if (QMessageBox::question(m_mw, tr("Move to Project Folder"),
            tr("Move this file\n%1\n\nto\n%2\n\nThe original will be kept in recovery. "
               "Media, backups and thumbnails stay where they are.")
                .arg(QDir::toNativeSeparators(file), QDir::toNativeSeparators(destination)),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes ||
        projectsDirectory() != root) return;
    const QString error = library::moveFlatProject(root, file, digest);
    if (!error.isEmpty()) {
        QMessageBox::warning(m_mw, tr("Move to Project Folder"), error);
        return;
    }
    projectPathChanged(file, destination);
}

void ProjectController::onRenameProjectFromPanel(const QString& oldName, const QString& newName,
                                                 const QString& filePath)
{
    if (m_saving || m_checkingUnsaved || filePath.isEmpty() || oldName == newName) return;
    const QString file = filePath;
    const QString target = newName;
    const QFileInfo fi(file);
    // A parent directory, a neighboring image or a .bak can be shared.
    // Only the selected primary file belongs to this rename.
    const QString error = library::renameProjectFile(file, target);
    if (!error.isEmpty()) {
        QMessageBox::warning(m_mw, tr("Rename Project"), error);
        return;
    }
    projectPathChanged(file, fi.absoluteDir().filePath(target + "." + fi.suffix()));
}

void ProjectController::projectPathChanged(const QString& oldPath, const QString& newPath)
{
    const auto name = QFileInfo(newPath).completeBaseName();
    auto* project = m_mw->currentProject();
    if (project && !project->filePath().empty() &&
        library::identity(QFileInfo(project->filePath()).absoluteFilePath()) == library::identity(oldPath)) {
        retireRecovery();
        project->setName(name.toStdString());
        project->setFilePath(QFileInfo(newPath).filesystemAbsoluteFilePath());
        refreshProjectIdentity();
        if (project->isModified() || (project->audioSessions() && project->audioSessions()->hasUnsavedChanges()))
            onAutoSave();
    }
    // Legacy name-keyed workspace/audio settings may belong to another
    // same-named project. Do not delete or overwrite them when moving a file.
    unpinExternalProject(oldPath);
    addToRecentFiles(newPath);
    refreshProjectsList();
    m_mw->statusBar()->showMessage(tr("Moved project to %1").arg(QDir::toNativeSeparators(newPath)), 5000);
}

void ProjectController::onDuplicateProjectFromPanel(const QString& selectedName, const QString& filePath)
{
    const QString name = selectedName;
    const QString srcPath = filePath;
    const QFileInfo srcFi(srcPath);
    if (!srcFi.exists()) {
        QMessageBox::warning(m_mw, "Error",
            QString("Can't find the project file for '%1':\n%2")
                .arg(name, QDir::toNativeSeparators(srcPath)));
        return;
    }

    // Thumbnails, workspace and AudioSync settings are keyed by name, so the
    // name must be unique across the whole list, not just in one folder.
    auto listed = [this](const QString& n) {
        return m_mw->projectPanel() && !m_mw->projectPanel()->projectFilePath(n).isEmpty();
    };

    // Use the same target convention as Save As. An external destination
    // is the exact file chosen in the dialog.
    const auto targetFor = [this](const QString& chosen) {
        const QFileInfo fi(chosen);
        return isExternalProjectPath(fi.absoluteFilePath()) ? fi.absoluteFilePath()
            : QDir(projectsDirectory()).absoluteFilePath(fi.completeBaseName() + "/" + fi.fileName());
    };

    // Start where the original's own folder sits, so the default copy lands
    // beside it as a sibling project folder.
    QString startDir = srcFi.absolutePath();
    if (QFileInfo(startDir).fileName().compare(srcFi.completeBaseName(), Qt::CaseInsensitive) == 0)
        startDir = QFileInfo(startDir).absolutePath();
    QString suggested = name + " (Copy)";
    for (int counter = 2; listed(suggested) || QFileInfo::exists(startDir + "/" + suggested); ++counter)
        suggested = name + QString(" (Copy %1)").arg(counter);

    // The dialog's own overwrite prompt is about <chosen>.rtp, which is not
    // the file written (see targetFor); the real target is checked below.
    QString chosen = startDir + "/" + suggested + ".rtp";
    QString dstPath, newName;
    for (;;) {
        chosen = QFileDialog::getSaveFileName(
            m_mw, "Duplicate Project", chosen, "ROUNDTABLE Projects (*.rtp)",
            nullptr, QFileDialog::DontConfirmOverwrite);
        if (chosen.isEmpty()) return;
        if (!chosen.endsWith(".rtp", Qt::CaseInsensitive))
            chosen += ".rtp";
        dstPath = targetFor(chosen);
        newName = QFileInfo(dstPath).completeBaseName();
        QString problem;
        if (!library::validLeaf(newName))
            problem = QString("The copy needs a name.");
        else if (listed(newName))
            problem = QString("There is already a project named '%1'.").arg(newName);
        else if (QFileInfo::exists(dstPath))
            problem = QString("A project file already exists at:\n%1")
                          .arg(QDir::toNativeSeparators(dstPath));
        if (problem.isEmpty()) break;
        QMessageBox::warning(m_mw, "Duplicate Project",
            problem + "\n\nChoose a different name or location.");
    }

    const QString newFolder = QFileInfo(dstPath).absolutePath();
    const auto result = library::importFile(srcPath, dstPath, library::Collision::Skip);
    if (!result.changed()) {
        QMessageBox::warning(m_mw, tr("Duplicate Project"),
            result.error.isEmpty() ? tr("The destination is in use. Choose a new file.") : result.error);
        return;
    }
    // Outside the projects folder the list only shows pinned projects.
    if (isExternalProjectPath(dstPath))
        pinExternalProject(dstPath);

    refreshProjectsList();
    m_mw->statusBar()->showMessage(
        QString("Duplicated as '%1' in %2")
            .arg(newName, QDir::toNativeSeparators(newFolder)), 5000);
}

void ProjectController::onRevealProjectInExplorer(const QString&, const QString& filePath)
{
    QFileInfo fi(filePath);
    if (fi.exists()) {
        rt::revealInExplorer(QDir::toNativeSeparators(fi.absoluteFilePath()));
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// New project from dropped media
// ═════════════════════════════════════════════════════════════════════════════

void ProjectController::onNewProjectForMedia(const QString& filePath, int64_t atTick, size_t trackIndex)
{
    if (!checkUnsavedChanges()) return;

    // Read media properties to set sequence resolution / frame rate
    uint32_t mediaW = 1920, mediaH = 1080;
    double mediaFps = 30.0;
    if (!filePath.isEmpty() && m_mw->mediaPool()) {
        uint64_t h = m_mw->mediaPool()->open(filePath.toStdString());
        if (h != 0) {
            const auto info = m_mw->mediaPool()->getInfo(h);
            if (info) {
                if (info->width  > 0) mediaW = info->width;
                if (info->height > 0) mediaH = info->height;
                if (info->fps    > 0) mediaFps = info->fps;
            }
        }
    }

    // Default to 30 fps for still images
    if (mediaFps <= 0.0) mediaFps = 30.0;

    // Derive project name from the dropped file
    QString baseName = filePath.isEmpty()
        ? QStringLiteral("New Project")
        : QFileInfo(filePath).completeBaseName();
    if (!library::validLeaf(baseName)) baseName = tr("New Project");
    QString projName = baseName;
    // Ensure unique name in the projects directory
    QString projDir = projectsDirectory();
    int counter = 0;
    while (QDir(projDir + "/" + projName).exists()) {
        ++counter;
        projName = baseName + "_" + QString::number(counter);
    }

    spdlog::info("Creating project from dropped media: {} ({}x{} @ {} fps)",
                 projName.toStdString(), mediaW, mediaH, mediaFps);

    auto project = Project::createNew(projName.toStdString());
    project->settings().setResolution(mediaW, mediaH);
    project->settings().setFrameRate(mediaFps);
    project->defaultSettings().setResolution(mediaW, mediaH);
    project->defaultSettings().setFrameRate(mediaFps);

    // Save the project
    QString projectFolder = projDir + "/" + projName;
    if (!library::safeAssetPath(projDir, projectFolder + "/" + projName + ".rtp") ||
        !QDir().mkpath(projectFolder)) {
        QMessageBox::warning(m_mw, tr("New Project"),
            tr("Could not create the project folder:\n%1").arg(projectFolder));
        return;
    }
    // Use wide-string conversion to preserve Unicode characters on Windows
    std::filesystem::path path =
        (projectFolder + "/" + projName + ".rtp").toStdWString();
    project->setFilePath(path);

    ProjectSerializer serializer;
    if (serializer.saveNew(*project, path)) {
        spdlog::info("Project saved to: {}", pathToUtf8(path));
        setCurrentProject(std::move(project));
        // Reset the Timeline dock layout to the canonical default
        // (loads the "USE_AS_DEFAULT" workspace preset from QSettings).
        if (!m_mw->dualMonitorWorkspaceActive() && m_mw->timelineWorkspace())
            m_mw->timelineWorkspace()->resetToDefaultDockLayout();
        refreshProjectsList();
        m_mw->statusBar()->showMessage(
            QString("Project '%1' created from dropped media").arg(projName), 3000);

        // Switch to the TIMELINE page so the user sees the result
        m_mw->setCurrentPage(Page::Timeline);

        // ── Place the dropped media on the timeline now that a project/sequence exists ──
        if (!filePath.isEmpty()) {
            // Add the file to the Project Bin
            if (auto* bin = m_mw->projectBin()) {
                namespace fs = std::filesystem;
                bin->addFiles({ fs::path(filePath.toStdWString()) });
            }

            // Open in MediaPool to get a handle for the clip
            uint64_t handle = 0;
            if (m_mw->mediaPool())
                handle = m_mw->mediaPool()->open(filePath.toStdString());

            // Re-emit mediaDropped so the normal clip-creation path places the
            // asset on the timeline at the exact position the user dragged it to.
            if (auto* tlp = m_mw->timelinePanel())
                emit tlp->mediaDropped(filePath, handle, atTick, trackIndex);
        }
    } else {
        spdlog::error("Failed to save new project: {}", pathToUtf8(path));
        QMessageBox::warning(m_mw, "Error",
            QString("Failed to create project '%1'").arg(projName));
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// Recent / Import / Export project handlers
// ═════════════════════════════════════════════════════════════════════════════

void ProjectController::onOpenRecentProjectFromPanel(const QString& selectedPath)
{
    // Saving rebuilds the Recent menu, including the triggering action.
    const QString filePath = selectedPath;
    if (!checkUnsavedChanges()) return;

    spdlog::info("Opening recent project: {}", filePath.toStdString());

    std::filesystem::path path = filePath.toStdWString();
    beginAsyncProjectLoad(path, tr("Opening project…"),
        [this, filePath, path](std::unique_ptr<Project> project) {
            if (!project) {
                m_mw->disengageLoadingOverlay();
                QMessageBox::warning(m_mw, "Error", "Failed to open " + filePath);
                return;
            }
            const QString loadedName = QFileInfo(filePath).completeBaseName();
            if (project->name() != loadedName.toStdString())
                project->setName(loadedName.toStdString());
            project->setFilePath(path);
            if (!setCurrentProject(std::move(project), loadedName)) return;
            addToRecentFiles(filePath);

            // Stay on the current tab (Projects) instead of restoring the
            // last active page for this project.
            m_mw->setCurrentPage(Page::Projects);

            m_mw->statusBar()->showMessage("Opened: " + QFileInfo(filePath).fileName(), 3000);
            releaseOpenLock();
        });
}

void ProjectController::onExportProject(const QString& name, const QString& dstPath, const QString& srcPath)
{
    // The native destination picker already confirms replacement.
    const auto result = library::importFile(srcPath, dstPath, library::Collision::Replace);
    if (result.changed() || result.status == library::ImportStatus::AlreadyHere)
        m_mw->statusBar()->showMessage(tr("Exported '%1' to %2").arg(name, dstPath), 3000);
    else
        QMessageBox::warning(m_mw, tr("Export Project"), result.error);
}

void ProjectController::onProjectsDirChanged(const QString& newDir)
{
    spdlog::info("Projects directory changed to: {}", newDir.toStdString());
    auto settings = rt::appSettings();
    settings.setValue("ProjectsDirectory", newDir);
    refreshProjectsList();
    m_mw->statusBar()->showMessage(
        "Projects folder: " + newDir, 3000);
}

void ProjectController::onNewProject()
{
    spdlog::info("File > New Project");
    // Switch to Projects page so user can name the project
    m_mw->setCurrentPage(Page::Projects);
    if (m_mw->projectPanel())
        m_mw->projectPanel()->nameInput()->setFocus();
}

void ProjectController::onOpenProject()
{
    if (!checkUnsavedChanges()) return;

    spdlog::info("File > Open Project");
    // Opens the file IN PLACE (e.g. on an external drive) — never copies it
    // into the projects folder.  addToRecentFiles() pins projects that live
    // outside the projects folder so they stay in the Projects list.
    auto settings = rt::appSettings();
    QString startDir = settings.value("Project/lastOpenDir").toString();
    if (startDir.isEmpty() || !QDir(startDir).exists())
        startDir = projectsDirectory();
    QString path = QFileDialog::getOpenFileName(
        m_mw, "Open Project", startDir,
        "ROUNDTABLE Projects (*.rtp);;All Files (*)");

    if (path.isEmpty()) return;
    settings.setValue("Project/lastOpenDir", QFileInfo(path).absolutePath());

    std::filesystem::path fsPath = path.toStdWString();
    beginAsyncProjectLoad(fsPath, tr("Opening project…"),
        [this, fsPath](std::unique_ptr<Project> project) {
            if (!project) {
                m_mw->disengageLoadingOverlay();
                QMessageBox::warning(m_mw, "Error",
                    "Failed to open the selected project file.");
                return;
            }
            const QString loadedName =
                QFileInfo(QString::fromStdWString(fsPath.wstring())).completeBaseName();
            if (project->name() != loadedName.toStdString())
                project->setName(loadedName.toStdString());
            project->setFilePath(fsPath);
            if (!setCurrentProject(std::move(project), loadedName)) return;
            if (!m_mw->restoreWorkspace("project/" + loadedName)
                && !m_mw->restoreWorkspace("last_session")) {
                if (!m_mw->dualMonitorWorkspaceActive() && m_mw->timelineWorkspace())
                    m_mw->timelineWorkspace()->resetToDefaultDockLayout();
            }
            addToRecentFiles(QString::fromStdWString(fsPath.wstring()));
            refreshProjectsList();  // show an externally-located project right away
            // Stay on the current tab (Projects) instead of switching to Timeline
            m_mw->setCurrentPage(Page::Projects);

            m_mw->statusBar()->showMessage("Project opened", 3000);
            releaseOpenLock();
        });
}

void ProjectController::onSaveProject()
{
    (void)saveAndReport(SaveMode::Save);
}

void ProjectController::onSaveProjectAs()
{
    (void)saveAndReport(SaveMode::SaveAs);
}

bool ProjectController::saveAndReport(SaveMode mode)
{
    if (!ensureAudioProject()) {
        m_mw->statusBar()->showMessage(tr("No project to save"), 3000);
        return false;
    }
    const auto result = saveProject(mode);
    if (result.status == SaveStatus::Failed) {
        const QString message = tr("Could not save the project to:\n%1\n\n%2")
            .arg(QDir::toNativeSeparators(result.path), result.error);
        if (m_saveServices.reportFailure)
            m_saveServices.reportFailure(message);
        else
            QMessageBox::warning(m_mw, tr("Save Failed"), message);
    }
    return result.status == SaveStatus::Saved;
}

void ProjectController::offerAudioSyncCopy(const std::filesystem::path& path)
{
    const QFileInfo source(path);
    const QString message = tr("The AudioSync data is incomplete, invalid or from a newer version. "
        "Your open project and the file on disk are unchanged.");
    if (path.empty() || !source.isFile()) {
        QMessageBox::warning(m_mw, tr("Cannot open AudioSync"), message);
        return;
    }
    QMessageBox box(QMessageBox::Warning, tr("Cannot open AudioSync"), message,
                    QMessageBox::Cancel, m_mw);
    box.setInformativeText(tr("%1\n\nSave a copy of the original file to keep all of its data?")
                           .arg(QDir::toNativeSeparators(source.absoluteFilePath())));
    auto* saveCopy = box.addButton(tr("Save Copy…"), QMessageBox::ActionRole);
    box.setDefaultButton(QMessageBox::Cancel);
    box.exec();
    if (box.clickedButton() != saveCopy) return;

    QString destination = m_saveServices.choosePath ? m_saveServices.choosePath()
        : QFileDialog::getSaveFileName(m_mw, tr("Save Original Project Copy"),
              source.dir().filePath(source.completeBaseName() + " - Copy.rtp"),
              tr("Roundtable projects (*.rtp)"), nullptr, QFileDialog::DontConfirmOverwrite);
    if (destination.isEmpty()) return;
    if (!destination.endsWith(".rtp", Qt::CaseInsensitive)) destination += ".rtp";
    // No reserialization, overwrite or change to the live project's identity.
    QFile original(source.absoluteFilePath());
    if (!original.copy(destination)) {
        QMessageBox::warning(m_mw, tr("Could not save copy"),
            tr("Choose a new filename in a writable folder.\n%1").arg(original.errorString()));
        return;
    }
    m_mw->statusBar()->showMessage(tr("Saved original project copy to %1")
        .arg(QDir::toNativeSeparators(destination)), 7000);
}

ProjectSaveState ProjectController::captureSaveState(const Project& project) const
{
    ProjectSaveState state;
    state.name = project.name();
    // SequenceTabsController synchronizes open, close and refresh immediately.
    // Reading the synchronized indices avoids dirtying the document on failure.
    state.openSequenceIndices = project.openSequenceIndices();
    if (const auto* bin = m_mw->projectBin()) {
        state.binItems = bin->exportBinItems();
        state.binFiles.reserve(state.binItems.size());
        for (const auto& item : state.binItems)
            state.binFiles.push_back(item.path);
        auto folders = bin->projectFolderState();
        state.binFolders.reserve(folders.size());
        for (auto& f : folders)
            state.binFolders.push_back({std::move(f.name), f.expanded, std::move(f.childKeys)});
    } else {
        state.binItems = project.binItems();
        state.binFiles = project.binFiles();
        state.binFolders = project.binFolders();
    }
    // Preserve the exact old bytes (including version and map order) until
    // an audio edit. The store survives panel replacement or detachment.
    const auto sessions = project.audioSessions();
    if (!sessions || (!sessions->hasUnsavedChanges() && !project.audioSyncBlob().empty()))
        state.audioSyncBlob = project.audioSyncBlob();
    else
        state.audioSyncBlob = sessions->serializeToBlob();
    return state;
}

ProjectController::SaveResult ProjectController::saveProject(SaveMode mode)
{
    if (m_saving) return {SaveStatus::Cancelled, {}, {}};
    QScopedValueRollback<bool> saving(m_saving, true);
    auto* project = ensureAudioProject();
    if (!project) return {SaveStatus::Failed, {}, tr("No open project.")};

    QString path = QString::fromStdString(pathToUtf8(project->filePath()));
    const bool saveAs = mode == SaveMode::SaveAs || path.isEmpty();
    bool overwrite = !saveAs;
    QString name = QString::fromStdString(project->name());
    if (saveAs) {
        const QString root = projectsDirectory();
        path = m_saveServices.choosePath ? m_saveServices.choosePath()
            : QFileDialog::getSaveFileName(m_mw, tr("Save Project As"), root,
                tr("ROUNDTABLE Projects (*.rtp)"), nullptr, QFileDialog::DontConfirmOverwrite);
        if (path.isEmpty() || project != m_mw->currentProject())
            return {SaveStatus::Cancelled, {}, {}};

        if (!path.endsWith(".rtp", Qt::CaseInsensitive)) path += ".rtp";
        const QFileInfo selected(path);
        name = selected.completeBaseName();
        if (!library::validLeaf(name))
            return {SaveStatus::Failed, path, tr("Choose a valid project name.")};

        // Only the managed library needs Name/Name.rtp. Elsewhere, preserve
        // the chosen file exactly, including a user-specified extension case.
        // A library folder belongs to just one project, even when Save As
        // was invoked from inside another project's folder.
        const bool managed = !isExternalProjectPath(selected.absoluteFilePath());
        path = managed ? QDir(root).absoluteFilePath(name + "/" + selected.fileName())
                       : selected.absoluteFilePath();
        const QFileInfo destination(path);
        overwrite = destination.exists();
        if (!library::safeAssetPath(destination.absolutePath(), path) ||
            (overwrite && !destination.isFile()))
            return {SaveStatus::Failed, path, tr("Choose a regular project file.")};

        // Workspace, fallback AudioSync and project cards are keyed by name.
        // Never silently alias a different listed project in another folder.
        if (auto* panel = m_mw->projectPanel()) {
            const QString listed = panel->projectFilePath(name);
            if (!listed.isEmpty() && QFileInfo(listed) != destination)
                return {SaveStatus::Failed, path,
                        tr("A project with this name is already listed at %1. Choose a different name.")
                            .arg(QDir::toNativeSeparators(listed))};
        }

        if (managed || overwrite) {
            const QString question = overwrite ? tr("Replace the existing project?\n\n%1")
                : tr("Save this project in its own library folder?\n\n%1");
            const bool confirmed = m_saveServices.confirmDestination
                ? m_saveServices.confirmDestination(path, overwrite)
                : QMessageBox::question(m_mw, tr("Save Project As"),
                    question.arg(QDir::toNativeSeparators(path)),
                    QMessageBox::Yes | QMessageBox::Cancel,
                    overwrite ? QMessageBox::Cancel : QMessageBox::Yes) == QMessageBox::Yes;
            if (!confirmed || project != m_mw->currentProject())
                return {SaveStatus::Cancelled, path, {}};
        }
        if (!QDir().mkpath(destination.absolutePath()))
            return {SaveStatus::Failed, path, tr("Could not create the project folder.")};
    }

    const auto target = QFileInfo(path).filesystemFilePath();
    const auto sessions = project->audioSessions();
    const auto audioRevision = sessions ? sessions->revision() : 0;
    auto state = captureSaveState(*project);
    state.name = name.toStdString();
    std::string error;
    const bool written = m_saveServices.write
        ? m_saveServices.write(*project, target, state, overwrite, error)
        : ProjectSerializer{}.saveWithState(*project, target, state, overwrite, error);
    if (!written)
        return {SaveStatus::Failed, path, error.empty()
            ? tr("Check permissions and available disk space.") : QString::fromStdString(error)};

    retireRecovery();
    // Keep the original document and all its consumers alive. Publish only
    // the exact values used for the verified file, never a second UI snapshot.
    if (saveAs) {
        project->setName(state.name);
        project->setFilePath(target);
    }
    project->setBinItems(std::move(state.binItems));
    project->setBinFiles(std::move(state.binFiles));
    project->setBinFolders(std::move(state.binFolders));
    project->setAudioSyncBlob(std::move(state.audioSyncBlob));
    const bool audioStillCurrent = !sessions || sessions->revision() == audioRevision;
    if (!audioStillCurrent) {
        sessions->invalidateSavedRevision();
        project->setModified(true);
        if (saveAs) refreshProjectIdentity();
        return {SaveStatus::Failed, path,
                tr("Audio changed during the write. Save again to keep the latest edits.")};
    }
    if (sessions) sessions->markSaved();
    project->setModified(false);

    if (saveAs) refreshProjectIdentity();
    m_mw->saveWorkspace("project/" + name);
    m_mw->saveWorkspace("last_session");
    if (m_mw->audioSync()) m_mw->audioSync()->saveProjectState(name);
    rt::appSettings().setValue("Project/" + name + "/activePage",
                               static_cast<int>(m_mw->currentPage()));
    addToRecentFiles(path);
    if (saveAs) refreshProjectsList();
    captureProjectThumbnail();
    m_mw->statusBar()->showMessage(tr("Project saved"), 3000);
    return {SaveStatus::Saved, path, {}};
}

// ═════════════════════════════════════════════════════════════════════════════

} // namespace rt
