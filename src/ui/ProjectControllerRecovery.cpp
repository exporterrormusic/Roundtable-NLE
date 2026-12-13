/*
 * MainWindowRecovery.cpp - Auto-save, crash recovery, and recent files.
 * Split from MainWindowProject.cpp.
 */

#include "ProjectController.h"
#include "LibraryFiles.h"
#include "MainWindow.h"
#include "NotificationCenter.h"
#include "PathUtils.h"
#include "QtHelpers.h"
#include "Settings.h"
#include "ShutdownPhases.h"
#include "CrashHandler.h"
#include "panels/audio/AudioSync.h"
#include "panels/monitors/ProgramMonitor.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "playback/PlaybackController.h"
#include "CompositeService.h"
#include "project/AutoSave.h"
#include "project/Project.h"
#include "project/ProjectSaveState.h"
#include "project/ProjectSerializer.h"
#include "../version.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QStatusBar>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>
#include <QVBoxLayout>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <thread>


namespace rt {

namespace {

constexpr auto kGpuRecoveryFileKey = "GpuRecovery/pendingFile";
constexpr auto kGpuRecoveryProjectKey = "GpuRecovery/originalProjectPath";
constexpr auto kGpuRestartGuardKey = "GpuRecovery/restartGuardUntilMs";
constexpr qint64 kGpuRestartGuardMs = 2 * 60 * 1000;

constexpr auto kRecoveryIdentity = "Recovery/identity";
constexpr auto kRecoveryFile = "Recovery/verifiedFile";
constexpr auto kRecoveryUntitled = "Recovery/untitled";
constexpr auto kGpuUntitledKey = "GpuRecovery/untitled";

QString recoveryPathText(const std::filesystem::path& path)
{
    return QString::fromStdString(pathToUtf8(path));
}

struct RecoveryWrite {
    std::filesystem::path identity;
    std::filesystem::path path;
    bool untitled{false};
    QString error;
};

size_t recoveryRetention()
{
    return static_cast<size_t>(std::max(1, appSettings().value("MaxAutoSaves", 20).toInt()));
}

// Both the worker and the synchronous last-chance GPU path get immutable
// bytes. Neither can publish into the original .rtp or change a dirty flag.
RecoveryWrite writeRecovery(const std::filesystem::path& identity, bool untitled,
                            const std::string& name, const std::vector<uint8_t>& data,
                            size_t keep, std::stop_token stop = {})
{
    RecoveryWrite result{identity, identity, untitled, {}};
    try {
        const auto folder = AutoSave::autoSaveFolder(identity);
        if (folder.empty()) {
            result.error = QObject::tr("No recovery folder is available.");
            return result;
        }
        result.path = folder;
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        if (ec) {
            result.error = QString::fromStdString(ec.message());
            return result;
        }
        result.path = AutoSave::makeTimestampedPath(folder, name);
        std::string error;
        if (stop.stop_requested()) {
            result.error = QObject::tr("Recovery cancelled.");
        } else if (!ProjectSerializer::saveSnapshot(data, result.path, error)) {
            result.error = QString::fromStdString(error);
        } else if (!stop.stop_requested()) {
            AutoSave::pruneAutoSaves(folder, keep, result.path);
        }
    } catch (const std::exception& ex) {
        result.error = QString::fromUtf8(ex.what());
    } catch (...) {
        result.error = QObject::tr("Unknown recovery write error.");
    }
    return result;
}

bool rememberRecovery(const std::filesystem::path& identity, bool untitled,
                      const std::filesystem::path& file, bool gpu = false)
{
    auto settings = appSettings();
    settings.setValue(kRecoveryIdentity, recoveryPathText(identity));
    settings.setValue(kRecoveryFile, recoveryPathText(file));
    settings.setValue(kRecoveryUntitled, untitled);
    if (gpu) {
        settings.setValue(kGpuRecoveryFileKey, recoveryPathText(file));
        settings.setValue(kGpuRecoveryProjectKey, recoveryPathText(identity));
        settings.setValue(kGpuUntitledKey, untitled);
    }
    settings.sync();
    return settings.status() == QSettings::NoError;
}

void clearRecoveryBookmark(QSettings& settings)
{
    // An explicit empty marker distinguishes a completed session from the
    // first launch after upgrading, where only LastProjectPath is available.
    settings.setValue(kRecoveryIdentity, QString{});
    settings.remove(kRecoveryFile);
    settings.remove(kRecoveryUntitled);
    settings.sync();
}

struct RecoveryChoice {
    std::filesystem::path identity;
    AutoSave::Entry entry;
    bool untitled;
};

QString snapshotDescription(const RecoveryChoice& choice)
{
    const QFileInfo file(choice.entry.path);
    QString owner = recoveryPathText(choice.identity);
    if (choice.untitled) {
        ProjectSerializer::Metadata metadata;
        owner = QObject::tr("Unsaved project");
        if (ProjectSerializer::readMetadata(choice.entry.path, metadata) && !metadata.name.empty())
            owner = QObject::tr("Unsaved — %1").arg(QString::fromStdString(metadata.name));
    }
    return QObject::tr("%1   %2 MB   %3\n%4%5")
        .arg(file.lastModified().toString("yyyy-MM-dd HH:mm:ss.zzz"))
        .arg(static_cast<double>(choice.entry.size) / (1024.0 * 1024.0), 0, 'f', 2)
        .arg(owner, file.fileName(),
             choice.entry.legacy ? QObject::tr("  (legacy copy, opens as unsaved)") : QString{});
}

// Normal shutdown remains orderly, but fatal shutdown gets a last-resort bound
// so Restart/Quit cannot strand an invisible process indefinitely.
void armFatalShutdownWatchdog()
{
    ShutdownManager::instance().markCloseStarted();
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::seconds(10));
        logForcedShutdown(10);
        std::_Exit(EXIT_FAILURE);
    }).detach();
}

} // namespace

// ═════════════════════════════════════════════════════════════════════════════
//  Auto-save
// ═════════════════════════════════════════════════════════════════════════════


QString ProjectController::untitledRoot() const
{
    if (!m_untitledRoot.isEmpty()) return m_untitledRoot;
    return QDir(userDataDir()).filePath("Recovery/Unsaved");
}

std::filesystem::path ProjectController::recoveryIdentity()
{
    const auto& projectPath = m_mw->currentProject()->filePath();
    if (!projectPath.empty()) return projectPath;
    if (m_untitledIdentity.empty()) {
        // A synthetic locator namespaces recovery files. It is never assigned
        // to Project::filePath, so Ctrl+S still opens the Save As dialog.
        const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        m_untitledIdentity = QFileInfo(QDir(untitledRoot()).filePath(id + "/Untitled.rtp"))
                                 .filesystemAbsoluteFilePath();
    }
    return m_untitledIdentity;
}

void ProjectController::retireRecovery()
{
    if (m_gpuRecovery) return;
    ++m_recoveryEpoch;
    m_recoveryQueued = false;
    m_recoveryWriter.requestStop();
    const auto* project = m_mw->currentProject();
    auto settings = appSettings();
    if (project) {
        const auto& identity = project->filePath().empty() ? m_untitledIdentity : project->filePath();
        if (!settings.contains(kRecoveryIdentity) ||
            (!identity.empty() && settings.value(kRecoveryIdentity).toString() == recoveryPathText(identity)))
            clearRecoveryBookmark(settings);
    }
    m_untitledIdentity.clear();
}

void ProjectController::reportRecoveryFailure(const QString& path, const QString& error)
{
    const QString message = tr("%1\n%2").arg(QDir::toNativeSeparators(path), error);
    spdlog::error("Auto-save failed: {}", message.toStdString());
    m_mw->statusBar()->showMessage(tr("Auto-save failed — %1").arg(message), 10000);
    if (auto* center = m_mw->notificationCenter()) {
        center->post(NotificationCenter::Severity::Error, tr("Auto-save failed"), message,
            tr("Retry"), [guard = QPointer<ProjectController>(this), epoch = m_recoveryEpoch] {
                if (guard && guard->m_recoveryEpoch == epoch)
                    guard->onAutoSave();
            });
    }
}

void ProjectController::onAutoSave()
{
    if (m_mw->isDestroying() || m_gpuRecovery || !ensureAudioProject()) return;
    ++m_recoveryRevision;
    if (m_recoveryQueued) return;
    m_recoveryQueued = true;
    if (m_recoveryWriting) return; // One trailing capture, even for a burst of renders.
    QTimer::singleShot(0, this, [this, epoch = m_recoveryEpoch] {
        if (epoch == m_recoveryEpoch) startRecoveryWrite();
    });
}

void ProjectController::startRecoveryWrite()
{
    m_recoveryQueued = false;
    auto* project = m_mw->currentProject();
    if (!project || m_mw->isDestroying() || m_gpuRecovery) return;

    const uint64_t epoch = m_recoveryEpoch;
    const uint64_t revision = m_recoveryRevision;
    try {
        // Project contains mutable timelines, tracks and media pointers. Only
        // the UI thread can traverse those. Hand the worker a frozen v48 image
        // for disk I/O, promotion, verification and scoped retention.
        const auto sessions = project->audioSessions();
        if (!project->isModified() && (!sessions || !sessions->hasUnsavedChanges())) return;
        const auto state = captureSaveState(*project);
        auto bytes = ProjectSerializer{}.serializeWithState(*project, state);
        const auto identity = recoveryIdentity();
        const bool untitled = project->filePath().empty();
        m_recoveryWriting = true;
        m_recoveryWriter.start("Project recovery",
            [this, epoch, revision, identity, untitled, name = state.name,
             bytes = std::move(bytes), keep = recoveryRetention()](std::stop_token stop) {
                auto result = writeRecovery(identity, untitled, name, bytes, keep, stop);
                QMetaObject::invokeMethod(this, [this, epoch, revision, result = std::move(result)] {
                    m_recoveryWriting = false;
                    if (m_mw->isDestroying() || m_gpuRecovery) return;
                    if (epoch == m_recoveryEpoch && m_mw->currentProject() &&
                        recoveryIdentity() == result.identity) {
                        const auto path = recoveryPathText(result.path);
                        if (!result.error.isEmpty()) {
                            reportRecoveryFailure(path, result.error);
                        } else if (!rememberRecovery(result.identity, result.untitled, result.path)) {
                            reportRecoveryFailure(path, tr("Copy saved, but automatic recovery could not be registered."));
                        } else if (revision == m_recoveryRevision) {
                            m_mw->statusBar()->showMessage(tr("Recovery copy saved"), 2000);
                        }
                    }
                    if (m_recoveryQueued) startRecoveryWrite();
                }, Qt::QueuedConnection);
            });
    } catch (const std::exception& ex) {
        m_recoveryWriting = false;
        reportRecoveryFailure(recoveryPathText(recoveryIdentity()), QString::fromUtf8(ex.what()));
    }
}

std::filesystem::path ProjectController::saveGpuRecoverySnapshot()
{
    // No queued writer may prune the emergency copy or supersede its marker.
    m_gpuRecovery = true;
    m_recoveryQueued = false;
    m_recoveryWriter.stop();
    m_recoveryWriting = false;
    try {
        auto* project = ensureAudioProject();
        if (!project) return {};
        const auto state = captureSaveState(*project);
        const auto result = writeRecovery(recoveryIdentity(), project->filePath().empty(), state.name,
            ProjectSerializer{}.serializeWithState(*project, state), recoveryRetention());
        if (!result.error.isEmpty()) {
            spdlog::error("GPU recovery failed at '{}': {}", pathToUtf8(result.path),
                          result.error.toStdString());
            return {};
        }
        if (!rememberRecovery(result.identity, result.untitled, result.path, true)) {
            spdlog::error("GPU copy saved but could not register restart: {}", pathToUtf8(result.path));
            return {};
        }
        return result.path;
    } catch (const std::exception& ex) {
        spdlog::error("GPU recovery snapshot failed: {}", ex.what());
        return {};
    }
}

void ProjectController::onRestoreFromAutoSave()
{
    std::vector<RecoveryChoice> choices;
    auto collect = [&](const std::filesystem::path& owner, bool untitled) {
        for (auto& entry : AutoSave::listAutoSaves(owner, !untitled))
            choices.push_back({owner, std::move(entry), untitled});
    };

    if (auto* project = m_mw->currentProject()) {
        collect(recoveryIdentity(), project->filePath().empty());
    } else {
        // File > Restore also works on the Projects page after a restart,
        // including when an earlier recovery prompt was declined.
        const QDir root(untitledRoot());
        for (const auto& folder : root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
            if (QUuid(folder.fileName()).isNull()) continue;
            collect(folder.filesystemAbsoluteFilePath() / "Untitled.rtp", true);
        }
        std::sort(choices.begin(), choices.end(), [](const auto& a, const auto& b) {
            return a.entry.time > b.entry.time;
        });
    }
    if (choices.empty()) {
        QMessageBox::information(m_mw, tr("Restore from Auto-Save"), m_mw->currentProject()
            ? tr("No recovery copies were found for this project.")
            : tr("No unsaved sessions were found. Open a saved project to see its recovery copies."));
        return;
    }

    QDialog dialog(m_mw);
    dialog.setWindowTitle(tr("Restore from Auto-Save"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* list = new QListWidget(&dialog);
    list->setObjectName("RecoveryCopies");
    list->setAlternatingRowColors(true);
    list->setSpacing(3);
    layout->addWidget(list);
    for (const auto& choice : choices) {
        auto* item = new QListWidgetItem(snapshotDescription(choice), list);
        const auto path = recoveryPathText(choice.entry.path);
        item->setData(Qt::UserRole, path);
        item->setToolTip(QDir::toNativeSeparators(path));
    }
    list->setCurrentRow(0);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Open | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(list, &QListWidget::itemDoubleClicked, &dialog, &QDialog::accept);
    dialog.resize(720, 420);
    const auto epoch = m_recoveryEpoch;
    if (dialog.exec() != QDialog::Accepted || !list->currentItem() || epoch != m_recoveryEpoch)
        return;

    const QString selected = list->currentItem()->data(Qt::UserRole).toString();
    for (const auto& choice : choices) {
        if (selected == recoveryPathText(choice.entry.path)) {
            restoreSnapshot(choice.identity, choice.untitled, choice.entry.path, false, false);
            return;
        }
    }
}

bool ProjectController::restoreSnapshot(const std::filesystem::path& identity, bool untitled,
                                        const std::filesystem::path& selected, bool automatic, bool gpu)
{
    // Re-list after the modal picker. A stale marker or a pruned selection
    // cannot authorize loading an arbitrary file or a sibling project's data.
    const auto files = AutoSave::listAutoSaves(identity, !untitled && (!automatic || gpu));
    auto start = std::find_if(files.begin(), files.end(),
        [&](const auto& entry) { return entry.path == selected; });
    bool fallback = start == files.end();
    if (!automatic && fallback) {
        QMessageBox::warning(m_mw, tr("Restore Failed"),
            tr("The selected copy is no longer available. Reopen the recovery list."));
        return false;
    }
    if (fallback) start = files.begin();

    const auto epoch = m_recoveryEpoch;
    std::filesystem::path unreadableAudio;
    for (auto it = start; it != files.end(); ++it) {
        // Legacy names are only hints. The user must choose the exact entry
        // and it must open as a separate unsaved document.
        if (it->legacy && (fallback || it->path != selected)) continue;
        auto project = ProjectSerializer{}.load(it->path);
        if (!project || !project->timeline()) {
            spdlog::warn("Skipping unreadable recovery copy '{}'", pathToUtf8(it->path));
            fallback = true;
            continue;
        }
        std::unique_ptr<DecodedAudioSync> audio;
        if (!project->audioSyncBlob().empty()) {
            audio = AudioSync::decodeBlob(project->audioSyncBlob());
            if (!audio) {
                spdlog::warn("Skipping recovery copy with invalid AudioSync '{}'", pathToUtf8(it->path));
                if (unreadableAudio.empty()) unreadableAudio = it->path;
                fallback = true;
                continue;
            }
        }

        const bool asCopy = untitled || it->legacy;
        if (!gpu || fallback || it->legacy) {
            QString prompt = fallback
                ? tr("The requested copy could not be opened. Restore this earlier copy instead?")
                : tr("Restore this recovery copy?");
            prompt += "\n\n" + snapshotDescription({identity, *it, untitled});
            prompt += asCopy ? tr("\n\nThis opens an unsaved project. Use Save As to keep it.")
                             : tr("\n\nThe original stays unchanged until you save.");
            if (QMessageBox::question(m_mw, tr("Recover Auto-Save"), prompt,
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) != QMessageBox::Yes) {
                if (automatic) {
                    auto settings = appSettings();
                    clearRecoveryBookmark(settings);
                }
                return false;
            }
        }
        if (epoch != m_recoveryEpoch || !checkUnsavedChanges()) return false;

        project->setFilePath(asCopy ? std::filesystem::path{} : identity);
        installProject(std::move(project), std::move(audio));
        if (untitled) m_untitledIdentity = identity;
        auto* recovered = m_mw->currentProject();
        recovered->setModified(true);
        if (!it->legacy && !rememberRecovery(identity, untitled, it->path))
            reportRecoveryFailure(recoveryPathText(it->path), tr("Could not register recovery for restart."));
        m_mw->statusBar()->showMessage(tr("Recovered %1 — save to keep these edits.")
            .arg(QFileInfo(it->path).fileName()), 7000);
        return true;
    }
    if (!unreadableAudio.empty()) {
        offerAudioSyncCopy(unreadableAudio);
        return false;
    }
    QMessageBox::warning(m_mw, tr("Recovery Failed"),
        tr("No readable copy was found for %1.\nThe original and recovery files were left untouched.")
            .arg(QDir::toNativeSeparators(recoveryPathText(identity))));
    return false;
}

void ProjectController::recoverPendingSnapshot()
{
    auto settings = appSettings();
    const QString gpuFile = settings.value(kGpuRecoveryFileKey).toString();
    if (!gpuFile.isEmpty()) {
        const QString owner = settings.value(kGpuRecoveryProjectKey).toString();
        if (!owner.isEmpty()) {
            restoreSnapshot(QFileInfo(owner).filesystemFilePath(),
                settings.value(kGpuUntitledKey, false).toBool(),
                QFileInfo(gpuFile).filesystemFilePath(), true, true);
        }
        settings.remove(kGpuRecoveryFileKey);
        settings.remove(kGpuRecoveryProjectKey);
        settings.remove(kGpuUntitledKey);
        settings.sync();
        return;
    }

    // A clean close records LastProjectPath too late to identify a crash.
    // Use the verified recovery bookmark. Read the old setting only when
    // upgrading a profile with no recovery bookmark yet.
    const bool upgrading = !settings.contains(kRecoveryIdentity);
    const QString owner = settings.value(upgrading ? "LastProjectPath" : kRecoveryIdentity).toString();
    if (owner.isEmpty()) return;
    const auto identity = QFileInfo(owner).filesystemFilePath();
    const bool untitled = !upgrading && settings.value(kRecoveryUntitled, false).toBool();
    auto file = upgrading ? AutoSave::findNewestAutoSave(identity)
        : QFileInfo(settings.value(kRecoveryFile).toString()).filesystemFilePath();
    if (file.empty()) return;

    if (!untitled) {
        std::error_code ec;
        const auto saved = std::filesystem::last_write_time(identity, ec);
        if (!ec) {
            const auto recovered = std::filesystem::last_write_time(file, ec);
            if (!ec && (recovered < saved || (upgrading && recovered == saved))) {
                clearRecoveryBookmark(settings);
                return;
            }
        }
    }
    restoreSnapshot(identity, untitled, file, true, false);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Crash recovery
// ═════════════════════════════════════════════════════════════════════════════

void ProjectController::checkCrashRecovery()
{
    auto settings = rt::appSettings();

    // ── Phase 7.A: Crash marker recovery ───────────────────────────────
    // Check if ROUNDTABLE crashed on the previous launch.  If so, show a
    // dialog offering to reset dock layout and workspace to safe defaults
    // plus three help-the-user actions: copy error, open logs folder,
    // and report on GitHub with a pre-filled issue.
    if (CrashHandler::hasCrashMarker()) {
        auto crashInfo = CrashHandler::readCrashMarker();
        spdlog::warn("Crash marker detected: {}", crashInfo.summary);

        const QString summary = QString::fromStdString(crashInfo.summary);
        const QString stack   = QString::fromStdString(crashInfo.stackTrace);
        const QString logDir  = QString::fromStdString(
            pathToUtf8(CrashHandler::crashDirectory()));

        QDialog dlg(m_mw);
        dlg.setWindowTitle(QStringLiteral("Crash Recovery"));
        auto* vbox = new QVBoxLayout(&dlg);

        auto* msg = new QLabel(
            QStringLiteral("ROUNDTABLE crashed on the last launch.\n\n"
                           "Crash details: %1\n\n"
                           "Would you like to reset the dock layout and workspace "
                           "to safe defaults?\n\n"
                           "• Reset & Continue — clears stored GPU cache settings\n"
                           "  and resets the layout.\n"
                           "• Continue — tries to restore your previous session.")
                .arg(summary),
            &dlg);
        msg->setWordWrap(true);
        vbox->addWidget(msg);

        auto* infoRow = new QHBoxLayout;
        auto* copyBtn      = new QPushButton(QStringLiteral("Copy Error Message"), &dlg);
        auto* openLogsBtn  = new QPushButton(QStringLiteral("Open Logs Folder"), &dlg);
        auto* reportBtn    = new QPushButton(QStringLiteral("Report on GitHub"), &dlg);
        infoRow->addWidget(copyBtn);
        infoRow->addWidget(openLogsBtn);
        infoRow->addWidget(reportBtn);
        vbox->addLayout(infoRow);

        auto* actionRow = new QHBoxLayout;
        auto* resetBtn = new QPushButton(QStringLiteral("Reset && Continue"), &dlg);
        auto* contBtn  = new QPushButton(QStringLiteral("Continue"), &dlg);
        resetBtn->setDefault(true);
        actionRow->addStretch();
        actionRow->addWidget(resetBtn);
        actionRow->addWidget(contBtn);
        vbox->addLayout(actionRow);

        // Format the error text once for both clipboard and report flows.
        const QString errorText = QStringLiteral("Crash: %1\n\nStack trace:\n%2")
                                      .arg(summary, stack);

        QObject::connect(copyBtn, &QPushButton::clicked, [&, errorText]() {
            QGuiApplication::clipboard()->setText(errorText);
            copyBtn->setText(QStringLiteral("Copied!"));
        });

        QObject::connect(openLogsBtn, &QPushButton::clicked, [logDir]() {
            QDesktopServices::openUrl(QUrl::fromLocalFile(logDir));
        });

        QObject::connect(reportBtn, &QPushButton::clicked, [&, errorText, summary, logDir]() {
            const QString desc = QInputDialog::getMultiLineText(
                &dlg, QStringLiteral("Report Crash on GitHub"),
                QStringLiteral("What were you doing when ROUNDTABLE crashed?\n"
                               "(Optional, but very helpful.)"),
                QString());
            if (desc.isNull()) return;  // user cancelled

            // Copy the full crash log so the user can paste it into the issue.
            QGuiApplication::clipboard()->setText(errorText);

            QString title = QStringLiteral("Crash: %1").arg(summary);
            if (title.length() > 80) title = title.left(77) + QStringLiteral("...");

            const QString body = QStringLiteral(
                "**What were you doing when it crashed?**\n%1\n\n"
                "**Crash log (copied to your clipboard — press Ctrl+V below):**\n\n"
                "<!-- Paste the full crash log here. -->\n\n"
                "---\n"
                "Roundtable %2\n"
                "Logs folder: %3")
                .arg(desc.isEmpty() ? QStringLiteral("(no description)") : desc,
                     QString::fromLatin1(ROUNDTABLE_VERSION),
                     logDir);

            QUrl url(QStringLiteral("https://github.com/ROUNDTABLE-TALK/roundtable/issues/new"));
            QUrlQuery q;
            q.addQueryItem(QStringLiteral("title"),  title);
            q.addQueryItem(QStringLiteral("body"),   body);
            q.addQueryItem(QStringLiteral("labels"), QStringLiteral("crash"));
            url.setQuery(q);
            QDesktopServices::openUrl(url);
        });

        QObject::connect(resetBtn, &QPushButton::clicked, [&]() { dlg.done(QDialog::Accepted); });
        QObject::connect(contBtn,  &QPushButton::clicked, [&]() { dlg.done(QDialog::Rejected); });

        const bool resetChosen = (dlg.exec() == QDialog::Accepted);

        if (resetChosen) {
            spdlog::info("Crash recovery: user chose to reset layout");

            // ── Reset dock layout to defaults ──────────────────────────
            m_mw->applyDefaultLayout();

            // ── Clear GPU cache settings ──────────────────────────────
            // Discard the obsolete CPU-fallback toggle. Roundtable has one
            // Vulkan rendering path; a reset must not silently disable it.
            settings.remove("GpuEnabled");

            // ── Reset workspace to default ────────────────────────────
            settings.remove("WorkspaceState");
            settings.remove("WorkspaceGeometry");

            // ── Clear any stored GPU cache paths ──────────────────────
            settings.remove("GpuCachePath");

            m_mw->statusBar()->showMessage(
                QStringLiteral("Layout reset to defaults (previous crash detected)"), 5000);

            // ── Shortcut config diagnostic ────────────────────────────
            // Store a hash of the current shortcut config so unexpected
            // changes between launches (could indicate corruption from
            // crash) can be detected.
            {
                QStringList shortcuts = settings.value("Shortcuts").toStringList();
                size_t hash = 0;
                for (const auto& s : shortcuts) {
                    hash ^= std::hash<std::string>{}(s.toStdString()) + 0x9e3779b9
                          + (hash << 6) + (hash >> 2);
                }
                settings.setValue("ShortcutConfigHash",
                                  QVariant::fromValue(static_cast<quint64>(hash)));
            }
        } else {
            spdlog::info("Crash recovery: user chose to continue without reset");
        }

        // Clear the marker regardless — we've handled it
        CrashHandler::clearCrashMarker();
    }

    recoverPendingSnapshot();
}

// ═════════════════════════════════════════════════════════════════════════════
//  Recent files
// ═════════════════════════════════════════════════════════════════════════════

void ProjectController::addToRecentFiles(const QString& filePath)
{
    auto settings = rt::appSettings();
    QStringList recent = settings.value("RecentFiles").toStringList();

    const auto key = library::identity(filePath);
    recent.removeIf([&](const QString& p) { return library::identity(p) == key; });
    recent.prepend(filePath);

    // Keep at most 10 entries
    while (recent.size() > 10)
        recent.removeLast();

    settings.setValue("RecentFiles", recent);

    // Projects living outside the projects folder (external drives etc.) are
    // pinned separately so they don't fall off the Projects list once ten
    // other projects have been opened.  Removed via Delete → "Remove from List".
    if (filePath.endsWith(".rtp", Qt::CaseInsensitive) && isExternalProjectPath(filePath))
        pinExternalProject(filePath);

    updateRecentFilesMenu();
}

void ProjectController::pinExternalProject(const QString& filePath)
{
    auto settings = rt::appSettings();
    QStringList pinned = settings.value("ExternalProjects").toStringList();
    const QString norm = library::identity(filePath);
    for (const auto& p : pinned)
        if (library::identity(p) == norm)
            return;
    pinned.append(QFileInfo(filePath).absoluteFilePath());
    settings.setValue("ExternalProjects", pinned);
}

bool ProjectController::isExternalProjectPath(const QString& filePath) const
{
    return !library::isManagedProject(projectsDirectory(), filePath);
}

void ProjectController::unpinExternalProject(const QString& filePath)
{
    auto settings = rt::appSettings();
    const QString norm = library::identity(filePath);
    auto dropMatches = [&norm](QStringList list) {
        list.erase(std::remove_if(list.begin(), list.end(), [&norm](const QString& p) {
            return library::identity(p) == norm;
        }), list.end());
        return list;
    };
    settings.setValue("ExternalProjects",
                      dropMatches(settings.value("ExternalProjects").toStringList()));
    settings.setValue("RecentFiles",
                      dropMatches(settings.value("RecentFiles").toStringList()));
    updateRecentFilesMenu();
}

void ProjectController::updateRecentFilesMenu()
{
    if (!m_mw->recentProjectsMenu()) return;
    m_mw->recentProjectsMenu()->clear();

    auto settings = rt::appSettings();
    QStringList recent = settings.value("RecentFiles").toStringList();

    if (recent.isEmpty()) {
        m_mw->recentProjectsMenu()->setEnabled(false);
        return;
    }

    m_mw->recentProjectsMenu()->setEnabled(true);
    for (const QString& path : recent) {
        QFileInfo fi(path);
#if !defined(ROUNDTABLE_DEBUG) && !defined(ROUNDTABLE_DEV_BUILD)
        // Skip dev-only projects in release builds
        if (QFileInfo::exists(fi.absolutePath() + "/_dev"))
            continue;
#endif
        auto* act = m_mw->recentProjectsMenu()->addAction(fi.fileName());
        act->setData(path);
        connect(act, &QAction::triggered, this, [this, path]() {
            onOpenRecentProjectFromPanel(path);
        });
    }

    m_mw->recentProjectsMenu()->addSeparator();
    m_mw->recentProjectsMenu()->addAction("Clear Recent", this, [this]() {
        auto s = rt::appSettings();
        s.remove("RecentFiles");
        updateRecentFilesMenu();
    });
}

// ─────────────────────────────────────────────────────────────────────────────
//  Fatal GPU failure — VK_ERROR_DEVICE_LOST or any non-recoverable Vulkan
//  error reported by GpuContext::tryRecover().  See GpuContext.cpp for why
//  we never try to re-init in-place.
// ─────────────────────────────────────────────────────────────────────────────

void ProjectController::showGpuFatalError()
{
    static bool s_alreadyShown = false;
    if (s_alreadyShown) return;
    s_alreadyShown = true;

    // Stop new rendering work immediately so background playback cannot keep
    // submitting commands through stale handles while the dialog is visible.
    if (m_mw->playbackController()) {
        m_mw->playbackController()->pause();
    }
    if (auto* workspace = m_mw->timelineWorkspace()) {
        if (auto* monitor = workspace->programMonitor())
            monitor->stopPlaybackPipeline();
        if (auto* compositor = workspace->compositeService())
            compositor->requestShutdown();
    }

    const auto recoveryPath = saveGpuRecoverySnapshot();

    auto settings = rt::appSettings();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 restartGuardUntil = settings.value(kGpuRestartGuardKey, 0).toLongLong();
    const bool restartBlocked = restartGuardUntil > now;
    if (!restartBlocked && restartGuardUntil != 0) {
        settings.remove(kGpuRestartGuardKey);
        settings.sync();
    }

    QMessageBox box(m_mw);
    box.setIcon(QMessageBox::Critical);
    box.setWindowTitle("GPU Error");
    box.setText("The GPU renderer has crashed and cannot continue.");
    QString details =
        "Roundtable detected an unrecoverable Vulkan device error "
        "(typically VK_ERROR_DEVICE_LOST from the graphics driver). "
        "Rendering cannot continue in this session. Restart Roundtable "
        "to restore GPU rendering.\n\n";
    if (!recoveryPath.empty()) {
        details += "A recovery copy was saved and will open automatically after restart.\n\n";
    } else if (m_mw->currentProject()) {
        details += "Roundtable could not write a recovery copy. Recent unsaved "
                   "changes may be lost.\n\n";
    }
    if (restartBlocked) {
        details += "Roundtable already restarted once after a recent GPU failure. "
                   "Automatic restart is disabled to prevent a restart loop.\n\n";
    }
    details +=
        "If this happens repeatedly, update your graphics driver or "
        "disable third-party overlays (NVIDIA App, OBS, Discord overlay).";
    box.setInformativeText(details);

    QPushButton* btnRestart = restartBlocked
        ? nullptr
        : box.addButton("Restart Now", QMessageBox::AcceptRole);
    QPushButton* btnQuit = box.addButton("Quit", QMessageBox::DestructiveRole);
    box.setDefaultButton(btnRestart ? btnRestart : btnQuit);
    box.exec();

    QAbstractButton* clicked = box.clickedButton();
    if (btnRestart && clicked == btnRestart) {
        const QString exe  = QCoreApplication::applicationFilePath();
        const QStringList args = QCoreApplication::arguments().mid(1);

        settings.setValue(kGpuRestartGuardKey, now + kGpuRestartGuardMs);
        settings.sync();
        if (!QProcess::startDetached(exe, args)) {
            settings.remove(kGpuRestartGuardKey);
            settings.sync();
            QMessageBox::critical(
                m_mw, "Restart Failed",
                "Roundtable could not start a new process. Your recovery copy "
                "was kept; start Roundtable manually to restore it.");
        }
    }

    // Closing the dialog is equivalent to Quit. Once a device is lost there
    // is no valid rendering session to return to.
    armFatalShutdownWatchdog();
    QCoreApplication::quit();
}

} // namespace rt
