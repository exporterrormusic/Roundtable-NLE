#include "panels/audio/AppendDialog.h"
#include <spdlog/spdlog.h>
/*
 * MainWindowUIBuild.cpp — buildPanels() extracted from MainWindowUI.cpp.
 *
 * Contains: buildPanels() — creates all 5 top-level pages (PROJECTS,
 * CHARACTERS, AUDIO, TIMELINE, EXPORT), wires all cross-panel signals,
 * registers playback-resolution shortcuts, and kicks off projects-list
 * population.
 */

#include "MainWindow.h"
#include "NotificationCenter.h"
#include "PathUtils.h"
#include "ProjectController.h"
#include "LibraryFiles.h"
#include "panels/library/LibraryImport.h"
#include "ClipRenderers.h"
#include "ShortcutManager.h"

// Composite service (for modal-dialog compositor suppression)
#include "CompositeService.h"
#include "playback/EngineContracts.h"

// Pages / panels
#include "panels/audio/AudioSync.h"
#include "panels/audio/RoundtableTalk.h"
#include "panels/audio/VoiceGenerationPanel.h"
#include "panels/audio/VoiceGenerationService.h"
#include "panels/characters/CharacterBrowser.h"
#include "panels/characters/CharacterShotPanel.h"
#include "panels/export/ExportPanel.h"
#include "panels/comfy/ComfyPanel.h"
#include "corridorkey/CorridorKeyService.h"
#include "panels/export/ExportRenderSession.h"
#include "panels/project/ProjectPanel.h"
#include "panels/characters/ShotComposer.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "panels/library/LibraryPanel.h"
#include "panels/backgrounds/BackgroundDownloadPanel.h"

// Spine cache warming after export
#include "spine/AnimationVideoCache.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/SpineClip.h"

// Delegated panel headers (for accessor forwarding)
#include "panels/effects/EffectsPanel.h"
#include "panels/project/HistoryPanel.h"
#include "panels/monitors/ProgramMonitor.h"
#include "playback/PlaybackScheduler.h"
#include "viewport/Viewport.h"
#include "panels/project/ProjectBin.h"
#include "panels/properties/PropertiesPanel.h"
#include "panels/effects/EffectControlsPanel.h"
#include "panels/monitors/SourceMonitor.h"
#include "panels/timeline/TimelinePanel.h"
#include "panels/captions/CaptionsPanel.h"

// Core
#include "command/CommandStack.h"
#include "audio/AudioEngine.h"
#include "playback/PlaybackController.h"
#include "playback/MediaPool.h"
#include "playback/MediaSourceService.h"
#include "spine/ModelManager.h"
#include "timeline/Timeline.h"
#include "timeline/AudioClip.h"
#include "timeline/VideoClip.h"

#include "project/Project.h"
#include "project/ProjectSerializer.h"
#include "spine/ShotPreset.h"

#include <QAction>
#include <QActionGroup>
#include <QDir>
#include <QDockWidget>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QInputDialog>
#include <QLineEdit>
#include <QMenuBar>
#include <QMessageBox>
#include <QProcess>
#include <QProgressBar>
#include <QPointer>
#include <QTemporaryDir>
#include <QWindow>
#include <QScreen>
#include <QStyle>
#include <QStackedWidget>
#include <QStatusBar>
#include <QButtonGroup>
#include <QPixmap>
#include <QPushButton>
#include <QSettings>
#include <QTimer>

#include "Settings.h"

#include <filesystem>
#include <map>
#include <set>

namespace rt {

// ═════════════════════════════════════════════════════════════════════════════
// Panel / page creation
// ═════════════════════════════════════════════════════════════════════════════

void MainWindow::buildPanels()
{
    if (m_panelsBuilt) return;

    // Suppress paint events during widget construction to prevent
    // paint -> layout -> repaint recursion while geometry is inconsistent.
    setUpdatesEnabled(false);

    spdlog::info("MainWindow::buildPanels() — creating tabbed pages");

    // ── Page 0: PROJECTS ────────────────────────────────────────────────
    m_projectPanel = new ProjectPanel(this);
    m_pageStack->addWidget(m_projectPanel);

    // ── Page 1: CHARACTERS (combined CharacterBrowser + ShotComposer) ────
    m_characterShotPanel = new CharacterShotPanel(this);
    if (auto composer = m_characterShotPanel->shotComposer()) {
        composer->setProperty("studioDeferLibraries",true);
    }
    if (m_modelManager) m_characterShotPanel->setModelManager(m_modelManager);
    {
        // Resolve shot presets directory relative to the application folder.
        // In the dev tree this walks up from build/bin/Release/ to the
        // project root; when installed it uses {app}\assets\presets\shots\.
        // The installer creates this with users-modify permissions so users
        // can save their own presets.
        std::filesystem::path presetsDir;
        QString appDir = QCoreApplication::applicationDirPath();
        QDir dir(appDir);
        bool found = false;
        for (int i = 0; i < 5; ++i) {
            QString candidate = dir.absoluteFilePath("assets/presets/shots");
            if (QDir(candidate).exists()) {
                presetsDir = candidate.toStdString();
                found = true;
                break;
            }
            dir.cdUp();
        }
        if (!found)
            presetsDir = (appDir + "/assets/presets/shots").toStdString();
        std::filesystem::create_directories(presetsDir);
        m_characterShotPanel->setPresetsDirectory(presetsDir);
    }
    m_pageStack->addWidget(m_characterShotPanel);

    // ── Page 2: AUDIO ───────────────────────────────────────────────────
    m_voiceGenerationService = new VoiceGenerationService(this);
    m_audioSync = new AudioSync(this);
    if (m_currentProject && m_currentProject->audioSessions())
        m_audioSync->bindAudioSessions(m_currentProject->audioSessions());
    if (m_commandStack) m_audioSync->setCommandStack(m_commandStack);
    if (m_audioEngine) m_audioSync->setAudioEngine(m_audioEngine);
    m_voiceGenerationPanel = new VoiceGenerationPanel(
        m_voiceGenerationService, this);
    m_voiceGenerationPanel->setAudioSync(m_audioSync);
    m_audioSync->setVoiceGenerationPanel(m_voiceGenerationPanel);
    m_pageStack->addWidget(m_audioSync);

    // Give AudioSync access to the ShotPresetManager for default shot lookup
    m_audioSync->setShotPresetManager(&m_characterShotPanel->shotComposer()->presetManager());

    // When a shot is saved in COMPOSE, refresh the Properties panel's shot
    // dropdown so it immediately reflects the new/updated preset.
    if (auto* tw = m_timelineWorkspace) {
        connect(m_characterShotPanel->shotComposer(), &ShotComposer::shotChanged,
                tw, [tw]() {
            if (auto* pp = tw->propertiesPanel())
                pp->refreshShotDropdown();
        });
    }

    // When a script is loaded, refresh the shot list so any newly-referenced
    // characters appear in the COMPOSE character filter (if they are downloaded
    // or have existing user-created shots).  Do NOT auto-create default shots.
    connect(m_audioSync, &AudioSync::scriptLoaded, this, [this](int /*lineCount*/) {
        if (m_destroying.load(std::memory_order_acquire)) return;
        if (m_characterShotPanel && m_characterShotPanel->shotComposer() && m_audioSync) {
            m_characterShotPanel->shotComposer()->refreshShotList();
        }
    });

    // Stable per-project key for the re-export QSettings entries (path of
    // a saved project; falls back to the project name for unsaved ones).
    auto audioSyncProjectKey = [this]() -> QString {
        if (!m_currentProject) return {};
        const auto& p = m_currentProject->filePath();
        if (!p.empty()) return QString::fromStdString(pathToUtf8(p));
        return QString::fromStdString(m_currentProject->name());
    };

    // Shared post-export steps for both "Export →" and "Re-export":
    // refresh the timeline UI, warm the Spine cache, force audio decode,
    // register the VO bin entries and land on the Timeline page.
    auto finishAudioSyncExport = [this](Timeline* targetTimeline, int count,
                                        bool quiet) {
        // Refresh the timeline UI. Use refreshTrackContents for lightweight
        // update — audio export may have added new tracks, but rebuildTracks
        // resets all track heights which the user has manually adjusted.
        if (m_timelineWorkspace && m_timelineWorkspace->timelinePanel()) {
            auto* panel = m_timelineWorkspace->timelinePanel();
            if(m_audioSync->property(studio2::RetakeRole).toBool())
                panel->refreshTrackContents();
            else
                panel->rebuildTracks();
            panel->notifyZoomChanged();
        }

        // ── Warm the Spine animation cache ─────────────────────────────
        // Proactively queue pre-renders for unique character/outfit pairs
        // on the timeline, so the timeline turns green (cached) immediately
        // instead of staying orange (uncached).  Cap at 10 pairs to avoid
        // flooding the cache worker with hundreds of jobs in large projects.
        static constexpr int kMaxWarmChars = 10;
        if (auto* cache = m_timelineWorkspace
                ? m_timelineWorkspace->animVideoCacheMutable() : nullptr) {
            std::set<std::pair<std::string, std::string>> queuedChars;
            bool capped = false;
            for (size_t ti = 0; ti < targetTimeline->trackCount() && !capped; ++ti) {
                auto* track = targetTimeline->track(ti);
                if (!track || track->type() != TrackType::Video) continue;
                for (size_t ci = 0; ci < track->clipCount() && !capped; ++ci) {
                    auto* clip = track->clip(ci);
                    if (!clip || clip->clipType() != ClipType::Spine) continue;
                    auto* sc = static_cast<SpineClip*>(clip);
                    auto key = std::make_pair(sc->characterName(),
                                               sc->outfit());
                    if (queuedChars.insert(key).second) {
                        if (queuedChars.size() > static_cast<size_t>(kMaxWarmChars)) {
                            spdlog::debug("Spine cache warm: capped at {}, "
                                          "remaining chars warmed on first use",
                                          kMaxWarmChars);
                            capped = true;
                            break;
                        }
                        cache->queueAllAnimations(sc->characterName(),
                                                   sc->outfit());
                    }
                }
            }
        }

        // Force a full blocking audio reload so every clip is decoded
        // and cached before the user presses Play.  Without this, the
        // first playback after export would hit cache misses for most
        // clips and they'd be silent.  Do NOT invalidate first — that
        // clears cached audio sources and triggers recomposite cascades.
        if (m_timelineWorkspace) {
            m_timelineWorkspace->ensureAudioSourcesLoaded();
        }

        // Keep full-length source recordings. Existing bin items (including
        // a legacy VO folder) keep their identities and user organization.
        if (auto* bin = projectBin()) {
            std::vector<std::filesystem::path> originals;
            for (const auto& source : m_audioSync->audioPaths()) {
                if (!source.empty()) originals.emplace_back(utf8ToPath(source));
            }
            for (int i = 0; i < m_audioSync->clipCount(); ++i) {
                const auto& clip = m_audioSync->clip(i);
                if (clip.matchState == 2 && !clip.sourceFile.empty())
                    originals.emplace_back(utf8ToPath(clip.sourceFile));
            }
            bin->addMissingFilesToNamedBin(originals, QStringLiteral("Raw Audio"), QString());
            std::set<std::filesystem::path> shared;
            for (size_t i = 0; i < targetTimeline->trackCount(); ++i) {
                auto* track = targetTimeline->track(i);
                for (size_t j = 0; j < track->clipCount(); ++j) {
                    auto* clip = track->clip(j);
                    if (!talk::generated(*clip)) continue;
                    if (auto* v = dynamic_cast<VideoClip*>(clip)) shared.insert(utf8ToPath(v->mediaPath()));
                    if (auto* a = dynamic_cast<AudioClip*>(clip)) shared.insert(utf8ToPath(a->mediaPath()));
                }
            }
            if (!shared.empty())
                bin->addMissingFilesToNamedBin({shared.begin(), shared.end()}, QStringLiteral("ROUNDTABLE TALK"), QString());
            bin->refreshSequences();
        }

        // Switch to the Timeline page
        setCurrentPage(Page::Timeline);

        if (quiet) {
            statusBar()->showMessage(
                tr("Re-exported %1 audio clip(s) — timeline updated in place.")
                    .arg(count), 6000);
        } else {
            QMessageBox::information(this, "Export Complete",
                QString("Exported %1 audio clip(s) to the timeline.").arg(count));
        }
    };

    // ── Export to Timeline: wire AudioSync → Timeline population ────────
    connect(m_audioSync, &AudioSync::exportRequested, this,
            [this, audioSyncProjectKey, finishAudioSyncExport]() {
        if (m_destroying.load(std::memory_order_acquire)) return;
        if (!m_audioSync || !m_currentProject) return;

        // Suppress GPU compositing during modal dialogs to prevent NVIDIA
        // driver stack overflow from paint events during QDialog::exec.
        struct ModalGuard {
            ~ModalGuard() { CompositeService::setModalDialogActive(false); }
        };
        CompositeService::setModalDialogActive(true);
        ModalGuard modalGuard;

        if(m_audioSync->property(studio2::TimingRole).isValid()) {
            auto current=m_currentProject->timeline();
            if(!current) return;
            if(!m_currentProject->show().empty())
                m_audioSync->setCurrentShow(m_currentProject->show());
            int count=m_audioSync->exportToTimeline(current);
            if(count>0) {
                m_audioSync->setProperty(studio2::TimingPlaced,true);
                finishAudioSyncExport(current,count,true);
                statusBar()->showMessage("Timing placeholder appended. Use Replace selected linked takes after recording.",6000);
            }
            return;
        }

        // Recordings used as they are: whole shots, not just their sound.
        if (m_audioSync->usesShowAssembly()) {
            assembleShow();
            return;
        }

        // ── Show picker: choose which show's default shots to use ───────
        // Default-shot resolution is per-show, so let the user pick which
        // show's defaults drive this export instead of silently falling back
        // to whichever show happens to resolve first.
        if (auto* mgr = m_audioSync->shotPresetManager()) {
            const auto& shows = mgr->knownShows();
            if (shows.size() > 1) {
                QStringList showItems;
                for (const auto& s : shows)
                    showItems << QString::fromStdString(s);

                // Pre-select the show this project is associated with; fall
                // back to AudioSync's current show if the project has none.
                int curIdx = 0;
                QString preferred = QString::fromStdString(m_currentProject->show());
                if (preferred.isEmpty())
                    preferred = QString::fromStdString(m_audioSync->currentShow());
                int found = showItems.indexOf(preferred);
                if (found >= 0) curIdx = found;

                bool ok = false;
                QString chosen = QInputDialog::getItem(
                    this, tr("Export — Show"),
                    tr("Use default shots from which show?"),
                    showItems, curIdx, /*editable*/ false, &ok);
                if (!ok) return;  // user cancelled the export
                m_audioSync->setCurrentShow(chosen.toStdString());
            } else if (shows.size() == 1) {
                m_audioSync->setCurrentShow(shows.front());
            }
        }

        // ── Warn about missing default shots ───────────────────────────
        {
            QStringList missingDefault = m_audioSync->missingDefaultShots();
            if (!missingDefault.isEmpty()) {
                auto reply = QMessageBox::warning(
                    this, tr("Missing Default Shots"),
                    tr("The following characters have no default shot set:\n\n  %1\n\n"
                       "Visual layers (Spine/background) will be missing for these characters "
                       "in the exported timeline.\n\n"
                       "Open Compose, save a shot, and click \"SET DEFAULT\" to fix.\n\n"
                       "Continue with export anyway?")
                        .arg(missingDefault.join(QStringLiteral("\n  "))),
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
                if (reply != QMessageBox::Yes) return;
            }
        }

        // ── Sequence picker: choose an existing sequence or create a new ──
        // one.  Always shown (even with a single sequence) so the user can
        // route the export wherever they want, or start a fresh sequence.
        Timeline* targetTimeline = nullptr;
        talk::Options layout;
        const auto& scriptSession = m_audioSync->audioSessions()->current();
        const bool buildTalk = talk::eligible(m_audioSync->currentShow(), scriptSession.script.get());
        {
            const QString kCreateNew =
                QStringLiteral("+  Create new sequence...");
            QStringList items;
            const int activeIdx =
                static_cast<int>(m_currentProject->activeSequenceIndex());
            for (size_t i = 0; i < m_currentProject->sequenceCount(); ++i) {
                auto* seq = m_currentProject->sequence(i);
                items << (seq ? QString::fromStdString(seq->name())
                              : QStringLiteral("Sequence %1").arg(i + 1));
            }
            const int createRow = items.size();
            items << kCreateNew;
            const auto manual = QString::fromUtf8(studio2::AppendChoice);
            const auto retake = QString::fromUtf8(studio2::RetakeChoice);
            int newLinesRow=-1;
            if(auto *cut=m_currentProject->timeline();cut && audiosync::isReexport(*cut)) {
                const auto &session=m_audioSync->audioSessions()->current();
                const auto confirmed=audiosync::exportedClips(session.script.get(),session.clips);
                const auto available=studio2::newLineLinks(*cut,session.script.get(),confirmed);
                if(!available.empty()) {
                    newLinesRow=items.size();
                    items << tr("Add new confirmed lines to end (%1)...").arg(available.size());
                }
                items << retake;
            }
            items << manual;

            bool ok = false;
            QString chosen = QInputDialog::getItem(
                this, "Export to Timeline",
                "Choose the sequence to export into:",
                items, buildTalk && m_currentProject->timeline() && m_currentProject->timeline()->duration() > 0
                    ? createRow : activeIdx, /*editable=*/false, &ok);
            if (!ok) return;

            const int chosenRow = items.indexOf(chosen);
            const bool newOnly=newLinesRow>=0 && chosenRow==newLinesRow;
            if (newOnly || chosen == manual || chosen == retake) {
                auto current=m_currentProject->timeline();
                if (!current) return;
                bool replace=chosen==retake;
                auto lines=studio2::chooseAppend(*m_audioSync,*current,replace,newOnly);
                if (lines.empty() || !m_currentProject || current!=m_currentProject->timeline()) return;
                m_audioSync->setProperty(studio2::AppendRole,lines);
                m_audioSync->setProperty(studio2::RetakeRole,replace);
                m_audioSync->setProperty(studio2::NewLinesRole,newOnly);
                const auto resetRoles=qScopeGuard([this]{
                    m_audioSync->setProperty(studio2::RetakeRole,{});
                    m_audioSync->setProperty(studio2::NewLinesRole,{});
                    m_audioSync->setProperty(studio2::AppendRole,{});
                });
                int appended=m_audioSync->exportToTimeline(current);
                if (appended>0) {
                    finishAudioSyncExport(current,appended,true);
                    statusBar()->showMessage((newOnly?tr("Added %1 linked lines at the end of the sequence."):replace?tr("Replaced %1 linked takes."):tr("Appended %1 audio ranges at the end of the sequence.")).arg(appended),6000);
                } else {
                    QMessageBox::warning(this,"Sync to Timeline",!m_audioSync->lastExportError().isEmpty()?
                        m_audioSync->lastExportError():replace?"Could not safely replace these takes. No changes applied.":"No valid audio ranges could be added.");
                }
                return;
            }
            const bool create = chosen == kCreateNew || chosenRow == createRow;
            if (buildTalk && (create || (chosenRow >= 0 && m_currentProject->sequence(chosenRow)->duration() == 0))) {
                const auto* script = scriptSession.script.get();
                const auto plan = audiosync::planExport(script, audiosync::exportedClips(script, scriptSession.clips));
                if (!talk::chooseLayout(this, layout, audioSyncProjectKey(), *script, plan)) return;
            }
            if (create) {
                // Prompt for a name, then create + switch to a fresh sequence.
                bool nameOk = false;
                const QString defaultName =
                    QString::fromStdString(m_currentProject->nextSequenceName());
                QString name = QInputDialog::getText(
                    this, "New Sequence", "Sequence name:",
                    QLineEdit::Normal, defaultName, &nameOk);
                if (!nameOk) return;
                if (name.trimmed().isEmpty()) name = defaultName;

                targetTimeline =
                    m_currentProject->addSequence(name.toStdString());
                if (!targetTimeline) return;
                // switchSequence() makes it active and refreshes tabs/panels.
                switchSequence(m_currentProject->sequenceCount() - 1);
            } else {
                const size_t idx = static_cast<size_t>(
                    chosenRow < 0 ? activeIdx : chosenRow);
                targetTimeline = m_currentProject->sequence(idx);
                if (idx != m_currentProject->activeSequenceIndex())
                    switchSequence(idx);
            }
        }
        if (!targetTimeline) return;

        int count = 0;
        if(!studio2::confirmSync(*m_audioSync,*targetTimeline)) return;
        count = m_audioSync->exportToTimeline(targetTimeline, &layout);
        if (count == 0 && !m_audioSync->lastExportError().isEmpty()) {
            QMessageBox::warning(this, "Sync to Timeline", m_audioSync->lastExportError());
            return;
        }
        if (count == AudioSync::kExportBlockedByLockedTrack) {
            QMessageBox::warning(this, "Locked Tracks",
                m_audioSync->lastExportError().isEmpty()
                    ? tr("Audio Sync cannot update this sequence while an export-owned track is locked.")
                    : m_audioSync->lastExportError());
            return;
        }
        if (count == 0) {
            QMessageBox::warning(this, "No Confirmed Clips",
                "No confirmed clips to export.\n"
                "Use the \xe2\x9c\x93 button to confirm clips before exporting.");
            return;
        }

        // Remember this export so the one-click "Re-export" button can
        // repeat it (same show, same sequence) with zero prompts.
        {
            QString seqName;
            for (size_t i = 0; i < m_currentProject->sequenceCount(); ++i) {
                auto* seq = m_currentProject->sequence(i);
                if (seq == targetTimeline) {
                    seqName = QString::fromStdString(seq->name());
                    break;
                }
            }
            QSettings settings;
            settings.setValue("AudioSyncReExport/project", audioSyncProjectKey());
            settings.setValue("AudioSyncReExport/show",
                              QString::fromStdString(m_audioSync->currentShow()));
            settings.setValue("AudioSyncReExport/sequence", seqName);
        }

        finishAudioSyncExport(targetTimeline, count, /*quiet=*/false);
    });

    // ── Re-export: repeat the last export with zero prompts ─────────────
    // Uses the show + sequence remembered by the last "Export →" for this
    // project.  exportToTimeline() runs incrementally when the sequence
    // already holds back-linked clips, so user timeline edits survive.
    connect(m_audioSync, &AudioSync::reExportRequested, this,
            [this, audioSyncProjectKey, finishAudioSyncExport]() {
        if (m_destroying.load(std::memory_order_acquire)) return;
        if (!m_audioSync || !m_currentProject) return;

        if (m_audioSync->usesShowAssembly()) return;
        QSettings settings;
        const QString storedProj =
            settings.value("AudioSyncReExport/project").toString();
        const QString storedShow =
            settings.value("AudioSyncReExport/show").toString();
        const QString storedSeq =
            settings.value("AudioSyncReExport/sequence").toString();

        Timeline* targetTimeline = nullptr;
        size_t targetIdx = 0;
        if (!storedSeq.isEmpty() && !storedProj.isEmpty()
            && storedProj == audioSyncProjectKey()) {
            for (size_t i = 0; i < m_currentProject->sequenceCount(); ++i) {
                auto* seq = m_currentProject->sequence(i);
                if (seq && QString::fromStdString(seq->name()) == storedSeq) {
                    targetTimeline = seq;
                    targetIdx = i;
                    break;
                }
            }
        }
        if (!targetTimeline) {
            QMessageBox::information(this, tr("Re-export"),
                tr("No previous export recorded for this project.\n"
                   "Use \"Export →\" once — after that, Re-export repeats "
                   "it into the same sequence with no prompts."));
            return;
        }

        if (!storedShow.isEmpty())
            m_audioSync->setCurrentShow(storedShow.toStdString());

        // No modal gauntlet: missing default shots only log here.
        {
            const QStringList missing = m_audioSync->missingDefaultShots();
            if (!missing.isEmpty())
                spdlog::warn("Re-export: {} character(s) have no default shot "
                             "set: {}", missing.size(),
                             missing.join(QStringLiteral(", ")).toStdString());
        }

        if (targetIdx != m_currentProject->activeSequenceIndex())
            switchSequence(targetIdx);

        int count = 0;
        if(!studio2::confirmSync(*m_audioSync,*targetTimeline)) return;
        count = m_audioSync->exportToTimeline(targetTimeline);
        if (count == 0 && !m_audioSync->lastExportError().isEmpty()) {
            QMessageBox::warning(this, "Re-export", m_audioSync->lastExportError());
            return;
        }
        if (count == AudioSync::kExportBlockedByLockedTrack) {
            QMessageBox::warning(this, "Locked Tracks",
                m_audioSync->lastExportError().isEmpty()
                    ? tr("Audio Sync cannot update this sequence while an export-owned track is locked.")
                    : m_audioSync->lastExportError());
            return;
        }
        if (count == 0) {
            QMessageBox::warning(this, "No Confirmed Clips",
                "No confirmed clips to export.\n"
                "Use the \xe2\x9c\x93 button to confirm clips before exporting.");
            return;
        }
        finishAudioSyncExport(targetTimeline, count, /*quiet=*/true);
    });

    // ── Page 3: TIMELINE (splitter-based layout) ────────────────────────
    m_timelineWorkspace = new TimelineWorkspace(this);
    m_timelineWorkspace->setCommandStack(m_commandStack);
    m_timelineWorkspace->setShortcutManager(m_shortcutManager);
    m_timelineWorkspace->setAudioEngine(m_audioEngine);
    m_timelineWorkspace->setPlaybackController(m_playbackController);
    // MediaPool must be set BEFORE timeline so that AnimationVideoCache
    // is available when preloadSpineAssets() runs — otherwise every
    // SpineClip loads its skeleton+atlas even when pre-rendered video
    // exists (wasting 50+ seconds and ~2 GB RAM).
    m_timelineWorkspace->setMediaPool(m_mediaPool);
    m_timelineWorkspace->setMediaSourceService(m_mediaSourceService);
    m_timelineWorkspace->setModelManager(m_modelManager);
    m_timelineWorkspace->setVoiceGenerationService(m_voiceGenerationService);
    m_timelineWorkspace->setVoiceScriptSource(m_audioSync);
    m_timelineWorkspace->setTimeline(m_timeline);
    m_timelineWorkspace->buildPanels();
    connect(m_voiceGenerationPanel,
            &VoiceGenerationPanel::approvedForProject,
            m_timelineWorkspace,
            &TimelineWorkspace::importApprovedVoiceClip);

    // Propagate GPU display mode from ProgramMonitor → TimelineWorkspace
    // so compositeFrame() can skip CPU readback when VulkanViewport is active.
    if (auto* pm = m_timelineWorkspace->programMonitor())
        m_timelineWorkspace->setGpuDisplayMode(pm->isGpuDisplayEnabled());

    // Wire ShotPresetManager to TimelineWorkspace for video character fallback
    if (m_characterShotPanel && m_characterShotPanel->shotComposer())
        m_timelineWorkspace->setShotPresetManager(&m_characterShotPanel->shotComposer()->presetManager());

    // Wire ShotPresetManager to PropertiesPanel for shot switching
    if (m_timelineWorkspace->propertiesPanel() && m_characterShotPanel && m_characterShotPanel->shotComposer()) {
        m_timelineWorkspace->propertiesPanel()->setShotPresetManager(
            &m_characterShotPanel->shotComposer()->presetManager());
    }

    // Wire animation video cache to ShotComposer for character cache indicators
    if (m_characterShotPanel && m_characterShotPanel->shotComposer())
        m_characterShotPanel->shotComposer()->setAnimVideoCache(m_timelineWorkspace->animVideoCache());

    // Wire animation video cache to CharacterBrowser for conversion badges + cache deletion
    if (m_characterShotPanel && m_characterShotPanel->characterBrowser())
        m_characterShotPanel->characterBrowser()->setAnimVideoCache(m_timelineWorkspace->animVideoCacheMutable());

    // Wire animation video cache (non-const) to ConversionPanel for manual conversion
    if (m_characterShotPanel)
        m_characterShotPanel->setAnimVideoCache(m_timelineWorkspace->animVideoCacheMutable());

    // When a character is downloaded, refresh the Library panel's CharactersPanel tree
    if (m_characterShotPanel && m_characterShotPanel->characterBrowser() && m_timelineWorkspace) {
        connect(m_characterShotPanel->characterBrowser(), &CharacterBrowser::downloadRequested,
                this, [this]() {
            if (m_destroying.load(std::memory_order_acquire)) return;
            if (m_timelineWorkspace && m_timelineWorkspace->libraryPanel())
                m_timelineWorkspace->libraryPanel()->refreshCurrentTab();
        });
    }

    // When Nikke backgrounds are downloaded, refresh the COMPOSE background library
    if (m_timelineWorkspace && m_timelineWorkspace->libraryPanel()
        && m_timelineWorkspace->libraryPanel()->nikkeBgsPanel()
        && m_characterShotPanel && m_characterShotPanel->shotComposer()) {
        connect(m_timelineWorkspace->libraryPanel()->nikkeBgsPanel(),
                &BackgroundDownloadPanel::backgroundsDownloaded,
                this, [this]() {
            if (m_destroying.load(std::memory_order_acquire)) return;
            if (m_characterShotPanel && m_characterShotPanel->shotComposer())
                m_characterShotPanel->shotComposer()->refreshBackgroundLibrary();
        });
    }

    m_pageStack->addWidget(m_timelineWorkspace);

    // ── Wire ProjectBin sequence signals ────────────────────────────────
    if (auto* bin = m_timelineWorkspace->projectBin()) {
        connect(bin, &ProjectBin::sequenceOpened, this,
                [this](size_t idx) { switchSequence(idx); });
        connect(bin, &ProjectBin::sequencesChanged, this, [this]() {
            if (m_destroying.load(std::memory_order_acquire)) return;
            if (!m_currentProject) return;
            if (auto* monitor = m_timelineWorkspace->sourceMonitor();
                monitor && monitor->isSequenceLoaded() &&
                monitor->sequenceIndex() >= m_currentProject->sequenceCount())
                monitor->clearClip();
            // Emitters still own the outgoing object here, including during undo.
            // Use the normal sequence handoff for transport, export and observers.
            if (m_currentProject->timeline() != m_timeline) {
                switchSequence(m_currentProject->activeSequenceIndex());
                return;
            }
            // The bin updates its own items before emitting this signal.
            // Rebuilding its tree here can destroy an active inline editor.
            if (m_timelineWorkspace)
                m_timelineWorkspace->refreshSequenceTabs();
        });
        connect(bin, &ProjectBin::sequenceSettingsChanged, this, [this]() {
            if (m_destroying.load(std::memory_order_acquire)) return;
            if (!m_currentProject) return;
            const auto& s = m_currentProject->settings();
            if (auto* pm = programMonitor()) {
                pm->setOutputResolution(s.resolution().width, s.resolution().height);
                pm->requestRefresh();
            }
            if (auto* ec = effectControlsPanel())
                ec->setSequenceResolution(s.resolution().width, s.resolution().height);
            if (m_playbackController)
                m_playbackController->setFrameRate(s.frameRate());
            if (m_timelineWorkspace && m_timelineWorkspace->timelinePanel())
                m_timelineWorkspace->timelinePanel()->setFrameRate(s.frameRate());
            if (auto* b = projectBin()) b->refreshSequences();
            if (m_timelineWorkspace)
                m_timelineWorkspace->refreshSequenceTabs();
        });
        connect(bin, &ProjectBin::nestSequenceRequested,
                this, [this](size_t seqIdx, const QString& seqName) {
            if (m_destroying.load(std::memory_order_acquire)) return;
            if (!m_currentProject || !m_timeline || !m_timelineWorkspace) return;
            // Prevent circular nesting: don't nest active sequence into itself
            if (seqIdx == m_currentProject->activeSequenceIndex()) return;
            m_timelineWorkspace->nestSequence(seqIdx, seqName);
        });

        // Propagated clip removal from the bin → refresh timeline views and
        // audio/composite caches (keeps playback consistent with the model).
        connect(bin, &ProjectBin::timelineClipsMutated, this, [this]() {
            if (m_destroying.load(std::memory_order_acquire)) return;
            if (m_timelineWorkspace) {
                if (auto* tp = m_timelineWorkspace->timelinePanel())
                    tp->rebuildTracks();
                m_timelineWorkspace->invalidateAudioSources();
                m_timelineWorkspace->refreshAfterUndoRedo();
            }
            if (auto* pm = programMonitor()) pm->refresh();
        });

        // A bin asset's bytes changed on disk (e.g. a recoloured Color
        // Matte) → re-decode it and refresh every timeline instance.
        connect(bin, &ProjectBin::mediaContentChanged, this,
                [this](const std::filesystem::path& path) {
            if (m_destroying.load(std::memory_order_acquire)) return;
            if (m_timelineWorkspace)
                m_timelineWorkspace->refreshChangedMedia(path);
            if (auto* pm = programMonitor()) pm->refresh();
        });

        // Double-click (or drag) media items → load in Source Monitor
        connect(bin, &ProjectBin::loadInSourceMonitor,
                this, [this](const std::filesystem::path& filePath, uint64_t mediaHandle) {
            if (m_destroying.load(std::memory_order_acquire)) return;
            auto* sm = sourceMonitor();
            if (!sm || !m_mediaPool) return;

            // The bin may hand us a stale or 0 handle (e.g. the grid had no
            // current selection).  loadClip() silently no-ops on an invalid
            // handle, which looks like "double-click does nothing", so fall
            // back to (re)opening the file by path.
            uint64_t handle = mediaHandle;
            if ((handle == 0 || !m_mediaPool->isValid(handle)) && !filePath.empty())
                handle = m_mediaPool->open(filePath);
            if (handle == 0 || !m_mediaPool->isValid(handle)) {
                spdlog::warn("loadInSourceMonitor: no valid media handle for '{}'",
                             pathToUtf8(filePath));
                return;
            }

            sm->loadClip(handle, m_mediaPool);

            // Opening a clip here makes the Source Monitor the transport
            // target so the next Space plays it (not the timeline).
            if (m_timelineWorkspace) {
                m_timelineWorkspace->setSourceTransportActive(true);
                // Bring the Source Monitor to the front (it may be tabbed
                // behind the Program Monitor) so the clip is actually visible.
                if (auto* dock = m_timelineWorkspace->dockForPanel(
                        QStringLiteral("Source Monitor"))) {
                    dock->show();
                    dock->raise();
                }
            }
        });
    }

    // ── Drive the loading progress bar + release the input lock on warmup ──
    connect(m_timelineWorkspace, &TimelineWorkspace::backgroundWarmupProgress,
            this, &MainWindow::setLoadingProgress);
    connect(m_timelineWorkspace, &TimelineWorkspace::backgroundWarmupFinished,
            this, &MainWindow::onBackgroundWarmupFinished);

    // ── Wire sequence tab bar to sequence switching ─────────────────────
    connect(m_timelineWorkspace, &TimelineWorkspace::sequenceTabChanged,
            this, [this](size_t idx) { switchSequence(idx); });

    connect(m_timelineWorkspace, &TimelineWorkspace::sequenceTabDuplicateRequested,
            this, [this](size_t index) {
        if (auto* bin = projectBin()) bin->duplicateSequence(index);
    });
    connect(m_timelineWorkspace, &TimelineWorkspace::sequenceTabRenameRequested,
            this, [this](size_t index) {
        auto* seq = m_currentProject ? m_currentProject->sequence(index) : nullptr;
        if (!seq) return;
        const auto id = seq->id();
        bool accepted = false;
        const auto name = QInputDialog::getText(this, tr("Rename Sequence"), tr("Sequence name"),
            QLineEdit::Normal, QString::fromStdString(seq->name()), &accepted).trimmed();
        if (!accepted || name.isEmpty() || !m_currentProject) return;
        auto* target = m_currentProject->sequence(index);
        if (target && target->id() == id)
            if (auto* bin = projectBin()) bin->renameSequence(index, name);
    });

    // ── Wire sequence tab settings request ──────────────────────────────
    connect(m_timelineWorkspace, &TimelineWorkspace::sequenceTabSettingsRequested,
            this, &MainWindow::onSequenceSettingsRequested);

    // ── Wire auto-create project on media drop ──────────────────────────
    connect(m_timelineWorkspace, &TimelineWorkspace::requestNewProjectForMedia,
            this, &MainWindow::onNewProjectForMedia);

    // ── Wire auto-created project from sequence creation ────────────────
    connect(m_timelineWorkspace, &TimelineWorkspace::autoProjectCreated,
            this, [this](Project* project) {
        if (m_destroying.load(std::memory_order_acquire)) return;
        // Disconnect old timeline from all consumers BEFORE destroying
        // the old project, otherwise dangling-pointer access will crash.
        if (m_timelineWorkspace)
            m_timelineWorkspace->setTimeline(nullptr);
        if (m_playbackController)
            m_playbackController->setTimeline(nullptr);
        if (m_exportPanel)
            m_exportPanel->setTimeline(nullptr);
        m_timeline = nullptr;

        // Capture standalone edits before the first write. A failed save must
        // leave the live store dirty so Save As and recovery can retry it.
        const auto sessions = m_audioSync ? m_audioSync->audioSessions() : nullptr;
        project->setAudioSessions(sessions);
        if (sessions && sessions->hasUnsavedChanges())
            project->setAudioSyncBlob(sessions->serializeToBlob());

        // Save the auto-created project to disk so it survives swaps and
        // can be reopened from the PROJECTS page later.  Without this, an
        // auto-created project (from Project Bin "New Sequence" with no
        // project open) is only kept in memory — if the user switches to
        // another project, the auto-created one is gone forever.
        {
            QString projName = QString::fromStdString(project->name());
            QString projDir = projectsDirectory();
            QString projectFolder = projDir + "/" + projName;
            std::filesystem::path savePath =
                (projectFolder + "/" + projName + ".rtp").toStdWString();
            ProjectSerializer serializer;
            if (library::validLeaf(projName) &&
                library::isManagedProject(projDir, QFileInfo(savePath).absoluteFilePath()) &&
                QDir().mkpath(projectFolder) && serializer.saveNew(*project, savePath)) {
                project->setFilePath(savePath);
                if (sessions) sessions->markSaved();
                spdlog::info("Auto-created project saved to: {}",
                             pathToUtf8(savePath));
                addToRecentFiles(QString::fromStdString(pathToUtf8(savePath)));
            } else {
                project->setFilePath({});
                project->setModified(true);
                statusBar()->showMessage(tr("Project not saved. Use Save As to choose a new location."), 8000);
                spdlog::warn("Failed to save auto-created project '{}'",
                             projName.toStdString());
            }
        }

        // MainWindow takes ownership of the auto-created project
        adoptCurrentProject(std::unique_ptr<Project>(project));
        if (m_currentProject->timeline()) {
            m_timeline = m_currentProject->timeline();
            if (m_timelineWorkspace)
                m_timelineWorkspace->setTimeline(m_timeline);
            if (m_playbackController)
                m_playbackController->setTimeline(m_timeline);
            if (m_exportPanel)
                m_exportPanel->setTimeline(m_timeline);
        }
        QString name = QString::fromStdString(m_currentProject->name());
        if (m_projectPanel)
            m_projectPanel->setCurrentProjectName(name, QString::fromStdString(pathToUtf8(m_currentProject->filePath())));
        setWindowTitle(QString("ROUNDTABLE NLE %1 \u2014 %2")
                       .arg(ROUNDTABLE_VERSION).arg(name));
        if (auto* bin = projectBin())
            bin->setProjectName(name);
    });

    // ── Page 4: EXPORT ──────────────────────────────────────────────────
    m_exportPanel = new ExportPanel(this);
    if (m_timeline) m_exportPanel->setTimeline(m_timeline);
    if (m_currentProject) m_exportPanel->setProject(m_currentProject.get());
    if (m_playbackController) m_exportPanel->setPlaybackController(m_playbackController);
    if (m_audioEngine) m_exportPanel->setAudioEngine(m_audioEngine);
    if (m_commandStack) m_exportPanel->setCommandStack(m_commandStack);
    m_exportPanel->setPreviewCallback(
        [this](int64_t tick, uint32_t w, uint32_t h, bool scrub)
            -> std::shared_ptr<CachedFrame> {
            // On the preview's own thread: only the workspace's renderer here.
            if (m_destroying.load(std::memory_order_acquire) || !m_timelineWorkspace)
                return nullptr;
            RenderRequest request;
            request.type = RenderRequestType::Still;
            request.quality = RenderQuality::Full;
            request.exactness = RenderExactness::ExactRequired;
            request.timelineTick = tick;
            request.outputWidth = w;
            request.outputHeight = h;
            request.scrubMode = scrub;
            request.stillFrame = true;
            request.preferGpuOutput = false;
            request.forceFullResolution = true;
            request.gpuSourceConvert = true;
            request.caller = "MainWindow::exportPreview";
            return m_timelineWorkspace->compositeFrame(request);
        });
    // Each queue run gets one isolated owner for preflight, snapshot-bound
    // compositing, and segment-cache write-through. Project switches can
    // replace the live preview graph without rebinding an in-flight export.
    m_exportPanel->setExportRenderSessionFactory(
        [this]() -> std::shared_ptr<ExportRenderSession> {
            if (m_destroying.load(std::memory_order_acquire) ||
                !m_timelineWorkspace) {
                return {};
            }
            return m_timelineWorkspace->createExportRenderSession();
        });
    // Queued jobs share the Program Monitor's published render snapshot
    // (includes every edit so far) instead of copying the whole project.
    m_exportPanel->setRenderSnapshotProvider(
        [this]() -> std::shared_ptr<const RenderSnapshot> {
            if (m_destroying.load(std::memory_order_acquire) ||
                !m_timelineWorkspace) {
                return {};
            }
            return m_timelineWorkspace->publishedSnapshot();
        });
    m_pageStack->addWidget(m_exportPanel);

    // ── Page 5: COMFYUI — green-screen takes → SCAIL driving clips ──────
    m_comfyPanel = new ComfyPanel(m_audioSync, this);
    m_pageStack->addWidget(m_comfyPanel);

    // CorridorKey (Ultra Key's "Render with CorridorKey"): setup + renders.
    // Effect Controls reaches it through CorridorKeyService::current().
    auto* corridorKey = new CorridorKeyService(this);
    corridorKey->setEditContextProvider([this]() -> CorridorKeyService::EditContext {
        if (m_destroying.load(std::memory_order_acquire)) return {};
        return {currentProject(), m_commandStack};
    });
    corridorKey->setGpuBusyProbe([this]() {
        return !m_destroying.load(std::memory_order_acquire) && m_comfyPanel
            && m_comfyPanel->isRendering();
    });
    // The controller queues capture with the current project generation.
    connect(m_comfyPanel, &ComfyPanel::renderRecorded, this, &MainWindow::onAutoSave);

    // Feed long-running work into the application-wide activity center.
    connect(m_exportPanel, &ExportPanel::exportStarted, this,
            [this](uint32_t jobId) {
        if (!m_notificationCenter || m_exportActivityTasks.contains(jobId)) return;
        QPointer<ExportPanel> panel(m_exportPanel);
        const auto taskId = m_notificationCenter->beginTask(
            tr("Exporting video"), tr("Preparing export job %1").arg(jobId), 0,
            [panel]() {
                if (panel && panel->cancelButton()) panel->cancelButton()->click();
            },
            [panel]() {
                if (panel && panel->startButton()) panel->startButton()->click();
            });
        m_exportActivityTasks.emplace(jobId, taskId);
    });
    connect(m_exportPanel, &ExportPanel::exportProgress, this,
            [this](uint32_t jobId, float percent) {
        if (!m_notificationCenter) return;
        const auto found = m_exportActivityTasks.find(jobId);
        if (found == m_exportActivityTasks.end()) return;
        m_notificationCenter->updateTask(
            found->second, static_cast<int>(std::lround(percent)),
            tr("Rendering export job %1").arg(jobId));
    });
    connect(m_exportPanel, &ExportPanel::exportFinished, this,
            [this](uint32_t jobId, bool success, const QString& message) {
        if (!m_notificationCenter) return;
        const auto found = m_exportActivityTasks.find(jobId);
        if (found == m_exportActivityTasks.end()) {
            if (success) m_notificationCenter->postSuccess(tr("Export complete"), message);
            else m_notificationCenter->postError(tr("Export failed"), message);
            return;
        }
        const auto taskId = found->second;
        m_exportActivityTasks.erase(found);
        const bool cancelled = message.contains(QStringLiteral("cancel"),
                                                Qt::CaseInsensitive);
        if (cancelled) {
            m_notificationCenter->finishTask(taskId, false, {}, false);
            m_notificationCenter->postInfo(tr("Export cancelled"), message);
        } else {
            m_notificationCenter->finishTask(taskId, success, message);
        }
    });

    if (auto* captions = m_timelineWorkspace->captionsPanel()) {
        connect(captions, &CaptionsPanel::transcriptionStarted, this,
                [this, captions]() {
            if (!m_notificationCenter) return;
            QPointer<CaptionsPanel> panel(captions);
            m_captionActivityTask = m_notificationCenter->beginTask(
                tr("Transcribing captions"), tr("Loading speech model..."), -1,
                [panel]() { if (panel) panel->requestTranscriptionCancel(); },
                [panel]() {
                    if (panel) QMetaObject::invokeMethod(
                        panel, "onTranscribe", Qt::QueuedConnection);
                });
        });
        connect(captions, &CaptionsPanel::transcriptionProgress, this,
                [this](int percent, const QString& status) {
            if (m_notificationCenter && m_captionActivityTask != 0)
                m_notificationCenter->updateTask(m_captionActivityTask, percent, status);
        });
        connect(captions, &CaptionsPanel::transcriptionFinished, this,
                [this](bool success, bool cancelled, const QString& message) {
            if (!m_notificationCenter) return;
            if (m_captionActivityTask != 0) {
                const auto taskId = m_captionActivityTask;
                m_captionActivityTask = 0;
                if (cancelled) {
                    m_notificationCenter->finishTask(taskId, false, {}, false);
                    m_notificationCenter->postInfo(tr("Transcription cancelled"), message);
                } else {
                    m_notificationCenter->finishTask(taskId, success, message);
                }
            } else if (success) {
                m_notificationCenter->postSuccess(tr("Captions ready"), message);
            } else {
                m_notificationCenter->postWarning(tr("Transcription"), message);
            }
        });
    }

    // Suspend the Program Monitor's playback pipeline while the Export
    // panel is playing its own preview.  Without
    // this, the shared PlaybackController makes the main FrameClock
    // keep firing, and the producer thread races that preview on
    // CompositeService::m_compositeMutex — the choppy-video /
    // smooth-audio bug on 60 fps ProRes preview playback.
    connect(m_exportPanel, &ExportPanel::previewPlaybackToggled,
            this, [this](bool playing) {
        if (m_destroying.load(std::memory_order_acquire)) return;
        if (auto* pm = programMonitor()) {
            if (auto* pipe = pm->pipeline())
                pipe->setExternallySuspended(playing);
        }
    });

    // ── Wire ProjectPanel signals ────────────────────────────────────
    connect(&library::changes(), &library::LibraryChanges::filesChanged, this,
            [this](const QStringList& paths) {
        for (const auto& path : paths) {
            const auto file = QFileInfo(path).filesystemAbsoluteFilePath();
            if (m_timelineWorkspace && m_mediaPool && m_mediaPool->isPathOpen(file))
                m_timelineWorkspace->refreshChangedMedia(file);
            else
                invalidateTierListRenderCache(pathToUtf8(file));
        }
    });
    connect(m_projectPanel, &ProjectPanel::createProject,
            this, &MainWindow::onCreateProjectFromPanel);
    connect(m_projectPanel, &ProjectPanel::openProject,
            m_projectController.get(), &ProjectController::onOpenProjectFromPanel);
    connect(m_projectPanel, &ProjectPanel::deleteProject,
            m_projectController.get(), &ProjectController::onDeleteProjectFromPanel);
    connect(m_projectPanel, &ProjectPanel::moveProjectToFolder,
            m_projectController.get(), &ProjectController::onMoveProjectToFolder);
    connect(m_projectPanel, &ProjectPanel::restoreProjectRequested,
            m_projectController.get(), &ProjectController::onRestoreProject);
    connect(m_projectPanel, &ProjectPanel::renameProject,
            m_projectController.get(), &ProjectController::onRenameProjectFromPanel);
    connect(m_projectPanel, &ProjectPanel::duplicateProject,
            m_projectController.get(), &ProjectController::onDuplicateProjectFromPanel);
    connect(m_projectPanel, &ProjectPanel::revealInExplorer,
            m_projectController.get(), &ProjectController::onRevealProjectInExplorer);
    connect(m_projectPanel, &ProjectPanel::openRecentProject,
            this, &MainWindow::onOpenRecentProjectFromPanel);
    connect(m_projectPanel, &ProjectPanel::exportProject,
            m_projectController.get(), &ProjectController::onExportProject);
    connect(m_projectPanel, &ProjectPanel::projectsDirChanged,
            this, &MainWindow::onProjectsDirChanged);
    connect(m_projectPanel, &ProjectPanel::assignProjectToShow, this,
            [this](const QString& name, const QString& filePath, const QString& show) {
        const std::string showStd = show.toStdString();
        // If this is the currently-open project, set it in memory (used
        // immediately by AudioSync) and mark modified — it persists on the
        // next save. Otherwise load the file, set the show, and save it back.
        const QString path = filePath.isEmpty() ? m_projectPanel->projectFilePath(name) : filePath;
        if (path.isEmpty()) return;
        if (m_currentProject && !m_currentProject->filePath().empty() &&
            library::sameFile(QFileInfo(m_currentProject->filePath()).absoluteFilePath(), path)) {
            m_currentProject->setShow(showStd);
            m_currentProject->setModified(true);
            if (m_audioSync) m_audioSync->setCurrentShow(showStd);
        } else {
            std::filesystem::path fp(path.toStdWString());
            ProjectSerializer ser;
            auto proj = ser.load(fp);
            if (!proj) {
                QMessageBox::warning(this, "Assign to Show",
                    "Could not open the project file to assign its show.");
                return;
            }
            proj->setShow(showStd);
            if (!ser.save(*proj, fp)) {
                QMessageBox::warning(this, "Assign to Show",
                    "Failed to save the project's show assignment.");
                return;
            }
        }
        statusBar()->showMessage(show.isEmpty()
            ? QString("Cleared show for '%1'").arg(name)
            : QString("Assigned '%1' to show \"%2\"").arg(name, show), 3000);
        // Refresh so the Assign-to-Show checkmark reflects the new assignment.
        refreshProjectsList();
    });
    connect(m_projectPanel, &ProjectPanel::openFromFile,
            this, &MainWindow::onOpenProject);
    connect(m_projectPanel, &ProjectPanel::openFilePath,
            this, &MainWindow::onOpenRecentProjectFromPanel);
    connect(m_projectPanel, &ProjectPanel::saveRequested,
            this, &MainWindow::onSaveProject);
    connect(m_projectPanel->refreshButton(), &QPushButton::clicked,
            this, &MainWindow::refreshProjectsList);

    // Give the project panel the projects directory for its file browser
    m_projectPanel->setProjectsDirectory(projectsDirectory());

    // Populate the projects list
    refreshProjectsList();

    // Start on the PROJECTS page for first launch
    setCurrentPage(Page::Projects);

    // F12: Remember last project path but don't auto-open it.
    //       The user should explicitly select a project from the Projects page.
    //       We still save/restore the path for "recent projects" convenience.
    {
        // (auto-load removed — start on Projects page every time)
    }

    // ── Playback resolution shortcuts (Alt+1/2/3/4) ────────────────────
    if (m_shortcutManager && m_timelineWorkspace) {
        auto* pm = m_timelineWorkspace->programMonitor();
        if (pm) {
            m_shortcutManager->registerAction(
                "view.res_full", "Playback Resolution: Full",
                QKeySequence(Qt::ALT | Qt::Key_1),
                [pm]() { pm->setPlaybackResolutionIndex(0); }, "View");
            m_shortcutManager->registerAction(
                "view.res_half", "Playback Resolution: 1/2",
                QKeySequence(Qt::ALT | Qt::Key_2),
                [pm]() { pm->setPlaybackResolutionIndex(1); }, "View");
            m_shortcutManager->registerAction(
                "view.res_quarter", "Playback Resolution: 1/4",
                QKeySequence(Qt::ALT | Qt::Key_3),
                [pm]() { pm->setPlaybackResolutionIndex(2); }, "View");
            m_shortcutManager->registerAction(
                "view.res_eighth", "Playback Resolution: 1/8",
                QKeySequence(Qt::ALT | Qt::Key_4),
                [pm]() { pm->setPlaybackResolutionIndex(3); }, "View");
        }
    }

    m_panelsBuilt = true;

    spdlog::info("MainWindow::buildPanels() — 5 pages created "
                 "({} timeline panels)", m_timelineWorkspace->dockCount());

    setUpdatesEnabled(true);
    updateGeometry();
    repaint();
}

// Lays the show's shots out on a sequence. Script Sync and the Assemble page
// share it, so both buttons do the same.
void MainWindow::assembleShow()
{
    if (m_destroying.load(std::memory_order_acquire)) return;
    if (!m_currentProject || !m_comfyPanel) return;
    struct ModalGuard {
        ~ModalGuard() { CompositeService::setModalDialogActive(false); }
    };
    CompositeService::setModalDialogActive(true);
    ModalGuard modalGuard;

    const QString kCreateNew = QStringLiteral("+  Create new sequence...");
    QStringList items;
    const int activeIdx = static_cast<int>(m_currentProject->activeSequenceIndex());
    for (size_t i = 0; i < m_currentProject->sequenceCount(); ++i) {
        auto* seq = m_currentProject->sequence(i);
        items << QStringLiteral("%1 · %2").arg(i + 1).arg(seq ? QString::fromStdString(seq->name()) : tr("Sequence"));
    }
    const int createRow = items.size();
    items << kCreateNew;
    // A finished cut is rarely continued: offer a new sequence unless this one is empty.
    bool empty = true;
    if (const auto* active = m_currentProject->timeline())
        for (size_t t = 0; t < active->trackCount(); ++t)
            empty = empty && (!active->track(t) || active->track(t)->clipCount() == 0);
    bool ok = false;
    const QString chosen = QInputDialog::getItem(
        this, "Sync to Timeline", "Put the shots at the end of which sequence?",
        items, empty ? activeIdx : createRow, /*editable=*/false, &ok);
    if (!ok) return;

    std::unique_ptr<Timeline> incoming;
    Timeline* target = nullptr;
    const int row = items.indexOf(chosen);
    if (row < 0) return;
    if (row == createRow) {
        bool nameOk = false;
        const QString defaultName = m_audioSync->activeScriptName().isEmpty()
            ? QString::fromStdString(m_currentProject->nextSequenceName())
            : m_audioSync->activeScriptName();
        QString name = QInputDialog::getText(this, "New Sequence", "Sequence name:",
                                             QLineEdit::Normal, defaultName, &nameOk);
        if (!nameOk) return;
        if (name.trimmed().isEmpty()) name = defaultName;
        incoming = std::make_unique<Timeline>();
        incoming->setName(name.toStdString());
        incoming->setSettings(m_currentProject->defaultSettings());
        incoming->addVideoTrack("Video 1");
        incoming->addAudioTrack("Audio 1");
        target = incoming.get();
    } else {
        target = m_currentProject->sequence(static_cast<size_t>(row));
    }
    if (!target) return;

    QString note;
    const int placed = m_comfyPanel->assembleIntoTimeline(target, incoming ? nullptr : m_commandStack, &note);
    if (placed <= 0) {
        QMessageBox::warning(this, "Sync to Timeline", note);
        return;
    }
    if (incoming) {
        if (!projectBin() || !projectBin()->addSyncedSequence(std::move(incoming))) {
            QMessageBox::warning(this, tr("Sync to Timeline"), tr("Could not add the new sequence."));
            return;
        }
    } else if (row != activeIdx) {
        switchSequence(static_cast<size_t>(row));
    }
    if (m_timelineWorkspace && m_timelineWorkspace->timelinePanel()) {
        m_timelineWorkspace->timelinePanel()->rebuildTracks();
        m_timelineWorkspace->timelinePanel()->notifyZoomChanged();
        m_timelineWorkspace->ensureAudioSourcesLoaded();
    }
    setCurrentPage(Page::Timeline);
    if (!note.isEmpty())
        QMessageBox::information(this, "Sync to Timeline",
                                 QString("Placed %1 shot(s).\n\n%2").arg(placed).arg(note));
}

// ═════════════════════════════════════════════════════════════════════════════

} // namespace rt
