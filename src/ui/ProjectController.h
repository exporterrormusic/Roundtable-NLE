/*
 * ProjectController.h — project lifecycle binder for MainWindow.
 *
 * Owns the implementation of everything project-file related:
 *   - new / open / save / save-as / import / export / rename / delete /
 *     duplicate / reveal, the recent-files list, and the projects dir
 *   - the async off-thread project load (beginAsyncProjectLoad) and the
 *     open input lock release
 *   - setCurrentProject (the big wiring step that points every panel at
 *     the new project)
 *   - auto-save + crash/auto-save recovery (checkCrashRecovery,
 *     onRestoreFromAutoSave) and the SRT import/export entry points
 *
 * Extracted from MainWindowProject*.cpp + MainWindowRecovery.cpp
 * (god-class decomposition, cleanup audit §3.1, second half).
 * NARROWED (no friend): the controller works exclusively through
 * MainWindow's public surface — the panel accessors plus the
 * core-service block (currentProject / adoptCurrentProject /
 * takeCurrentProject, timeline / setTimeline, commandStack,
 * playbackController, mediaPool, audioEngine, recentProjectsMenu,
 * isDestroying, and the loading-overlay methods).  MainWindow keeps
 * its public/slot surface as one-line shims so menu/panel connects
 * and main.cpp are untouched.  Dialogs are parented to the MainWindow
 * widget (m_mw).
 *
 * Definitions: ProjectController.cpp, ProjectControllerSet.cpp,
 * ProjectControllerHandlers.cpp, ProjectControllerMisc.cpp,
 * ProjectControllerRecovery.cpp (one per former MainWindow* TU).
 */
#pragma once

#include <QObject>
#include <QMessageBox>
#include <QString>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "threading/WorkerThread.h"

namespace rt {

class MainWindow;
class Project;
struct ProjectSaveState;
struct DecodedAudioSync;

class ProjectController : public QObject {
public:
    explicit ProjectController(MainWindow* mw) : m_mw(mw) {}
    ~ProjectController() override;

    // ── New / open / save ───────────────────────────────────────────────
    void onNewProject();
    void onOpenProject();
    void onSaveProject();
    void onSaveProjectAs();

    enum class SaveMode { Save, SaveAs };
    enum class SaveStatus { Saved, Cancelled, Failed };
    struct SaveResult {
        SaveStatus status;
        QString path;
        QString error;
    };

    // Empty callbacks use the native dialogs and the verified project writer.
    struct SaveServices {
        std::function<QMessageBox::StandardButton()> askUnsaved;
        std::function<QString()> choosePath;
        std::function<bool(const QString&, bool)> confirmDestination;
        std::function<bool(const Project&, const std::filesystem::path&,
                           const ProjectSaveState&, bool, std::string&)> write;
        std::function<void(const QString&)> reportFailure;
    };
    void setSaveServices(SaveServices services) { m_saveServices = std::move(services); }
    [[nodiscard]] SaveResult saveProject(SaveMode mode = SaveMode::Save);

    // ── ProjectPanel handlers ───────────────────────────────────────────
    void onCreateProjectFromPanel(const QString& name, uint32_t resW, uint32_t resH,
                                  double fps, const QString& saveDir);
    void onOpenProjectFromPanel(const QString& name, const QString& filePath = {});
    void onDeleteProjectFromPanel(const QString& name, const QString& filePath);
    void onRenameProjectFromPanel(const QString& oldName, const QString& newName, const QString& filePath);
    void onDuplicateProjectFromPanel(const QString& name, const QString& filePath);
    void onRevealProjectInExplorer(const QString& name, const QString& filePath);
    void onNewProjectForMedia(const QString& filePath, int64_t atTick, size_t trackIndex);
    void onOpenRecentProjectFromPanel(const QString& filePath);
    void onExportProject(const QString& name, const QString& dstPath, const QString& filePath);
    void onMoveProjectToFolder(const QString& filePath);
    void onRestoreProject();
    void onProjectsDirChanged(const QString& newDir);

    // ── SRT subtitles / chapters ────────────────────────────────────────
    void onImportSrt();
    void onExportSrt();
    void onExportChapters();

    // ── Core lifecycle ──────────────────────────────────────────────────
    [[nodiscard]] QString projectsDirectory() const;
    void refreshProjectsList();
    bool setCurrentProject(std::unique_ptr<Project> project, const QString& legacySettingsName = {});
    [[nodiscard]] bool checkUnsavedChanges();
    void captureProjectThumbnail();
    void beginAsyncProjectLoad(
        const std::filesystem::path& path,
        const QString& busyMessage,
        std::function<void(std::unique_ptr<Project>)> continuation);
    void releaseOpenLock();

    // ── Recent files ────────────────────────────────────────────────────
    void addToRecentFiles(const QString& filePath);
    void updateRecentFilesMenu();
    /// True when the .rtp lives outside projectsDirectory() (e.g. external drive).
    [[nodiscard]] bool isExternalProjectPath(const QString& filePath) const;
    /// Keep an external project on the Projects list (no-op if already pinned).
    void pinExternalProject(const QString& filePath);
    /// Drop an external project from the Projects list (file is untouched).
    void unpinExternalProject(const QString& filePath);

    // ── Auto-save / recovery ────────────────────────────────────────────
    void onAutoSave();
    void onRestoreFromAutoSave();
    void checkCrashRecovery();
    void showGpuFatalError();
    [[nodiscard]] bool recoveryPending() const noexcept { return m_recoveryQueued || m_recoveryWriting; }
    /// Invalidate queued work only once a save, replacement or close is committed.
    void retireRecovery();

private:
    Project* ensureAudioProject();
    [[nodiscard]] bool saveAndReport(SaveMode mode);
    [[nodiscard]] ProjectSaveState captureSaveState(const Project& project) const;
    void installProject(std::unique_ptr<Project> project, std::unique_ptr<DecodedAudioSync> audio,
                        const QString& legacySettingsName = {});
    void offerAudioSyncCopy(const std::filesystem::path& file);
    void refreshProjectIdentity();
    void projectPathChanged(const QString& oldPath, const QString& newPath);
    SaveServices m_saveServices;
    bool m_saving{false};
    bool m_checkingUnsaved{false};

    friend struct ProjectRecoveryTestAccess;
    [[nodiscard]] std::filesystem::path recoveryIdentity();
    [[nodiscard]] QString untitledRoot() const;
    void startRecoveryWrite();
    void reportRecoveryFailure(const QString& path, const QString& error);
    void recoverPendingSnapshot();
    bool restoreSnapshot(const std::filesystem::path& identity, bool untitled,
                         const std::filesystem::path& selected, bool automatic, bool gpu);
    [[nodiscard]] std::filesystem::path saveGpuRecoverySnapshot();

    // UI-owned state. The worker owns only serialized bytes and paths.
    WorkerThread m_recoveryWriter;
    uint64_t m_recoveryEpoch{0};
    uint64_t m_recoveryRevision{0};
    bool m_recoveryQueued{false};
    bool m_recoveryWriting{false};
    bool m_gpuRecovery{false};
    std::filesystem::path m_untitledIdentity;
    QString m_untitledRoot;

    struct ProjectLoadTask {
        std::shared_ptr<std::atomic<bool>> finished;
        WorkerThread worker;
    };

    MainWindow* m_mw{nullptr};

    // Project parsing cannot safely outlive MainWindow/ProjectController.
    // Completed tasks are reaped on the UI thread; destruction cancels and
    // joins every remaining parse before the MainWindow dependencies vanish.
    std::atomic<uint64_t> m_projectLoadGeneration{0};
    std::vector<ProjectLoadTask> m_projectLoadTasks;

};

} // namespace rt
