/*
 * TimelinePanelMenus.cpp - Context menu implementations for TimelinePanel.
 * Split from TimelinePanel.cpp for maintainability.
 */

#include "panels/timeline/TimelinePanel.h"

#include "project/Project.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "audiofx/FxChain.h"
#include "timeline/AudioClip.h"
#include "timeline/VideoClip.h"
#include "timeline/ImageClip.h"
#include "timeline/SequenceClip.h"
#include "timeline/EditOperations.h"
#include "command/Command.h"
#include "command/LambdaCommand.h"
#include "command/CompoundCommand.h"
#include "command/CommandStack.h"
#include "command/commands/EffectCommands.h"
#include "effects/Effect.h"
#include "effects/EffectStack.h"
#include "audio/AudioFile.h"
#include "AudioStreamLabels.h"
#include "PathUtils.h"
#include "analysis/OmniShotDetector.h"
#include "decode/VideoDecoder.h"
#include "decode/VideoFrameMapping.h"
#include "Constants.h"

#include <QMenu>
#include <QAction>
#include <QInputDialog>
#include <QDialog>
#include <QVBoxLayout>
#include <QFormLayout>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QComboBox>
#include <QCheckBox>
#include <QLineEdit>
#include <QColorDialog>
#include <QLabel>
#include <QPixmap>
#include <QIcon>
#include <QProcess>
#include <QFileInfo>
#include <QFileDialog>
#include <QDir>
#include <QProgressDialog>
#include <QPointer>
#include <QMessageBox>
#include <QTimer>
#include <QScrollArea>
#include <QPushButton>

#include <spdlog/spdlog.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace rt {
// ═════════════════════════════════════════════════════════════════════════════
//  Clip context menu (Premiere Pro-style right-click menu)
// ═════════════════════════════════════════════════════════════════════════════

void TimelinePanel::showClipContextMenu(const QPointF& globalPos, const ClipRef& ref)
{
    if (!m_timeline) return;

    Track* track = m_timeline->track(ref.trackIndex);
    if (!track) return;
    size_t idx = track->findClipIndexById(ref.clipId);
    if (idx >= track->clipCount()) return;
    Clip* clip = track->clip(idx);
    if (!clip) return;

    // Ensure this clip is selected
    if (!m_selection.isSelected(ref)) {
        m_selection.clear();
        m_selection.selectClip(ref, false);
        emit selectionChanged();
    }

    QMenu menu(this);

    // ── Cut / Copy / Paste ──────────────────────────────────────────────
    QAction* cutAction   = menu.addAction("Cut                  Ctrl+X");
    QAction* copyAction  = menu.addAction("Copy                 Ctrl+C");
    QAction* pasteAction = menu.addAction("Paste                Ctrl+V");
    pasteAction->setEnabled(!m_clipboard.empty());

    menu.addSeparator();

    // ── Delete / Ripple Delete ──────────────────────────────────────────
    QAction* deleteAction       = menu.addAction("Delete (Lift)        Del");
    QAction* rippleDeleteAction = menu.addAction("Ripple Delete        Shift+Del");

    menu.addSeparator();

    // ── Split at Playhead ───────────────────────────────────────────────
    QAction* splitAction = menu.addAction("Split at Playhead    F");

    // ── Enable / Disable ────────────────────────────────────────────────
    QAction* enableAction = menu.addAction(clip->isEnabled() ? "Disable Clip" : "Enable Clip");

    // ── Nest ────────────────────────────────────────────────────────────
    QAction* nestAction = menu.addAction("Nest...");
    nestAction->setEnabled(m_selection.clips().size() >= 1);

    // ── Open Nested Sequence ────────────────────────────────────────────
    QAction* openNestedAction = nullptr;
    uint64_t nestedId = 0;
    if (auto* seqClip = dynamic_cast<SequenceClip*>(clip)) {
        openNestedAction = menu.addAction("Open Nested Sequence");
        if (const auto* project = m_timeline->owningProject()) {
            if (const auto* nested = project->sequence(project->resolveSequenceIndex(*seqClip)))
                nestedId = nested->id();
        }
        openNestedAction->setEnabled(nestedId != 0);
    }

    menu.addSeparator();

    // ── Speed / Duration ────────────────────────────────────────────────
    QAction* speedAction = menu.addAction("Speed/Duration...");

    // ── Freeze Frame (video clips only) ─────────────────────────────────
    QAction* freezeFrameAction = nullptr;
    QAction* sceneDetectAction = nullptr;
    if (dynamic_cast<VideoClip*>(clip)) {
        freezeFrameAction = menu.addAction("Insert Freeze Frame");
        sceneDetectAction = menu.addAction("Detect Scene Cuts (AI)...");
        sceneDetectAction->setToolTip("OmniShotCut AI — requires Python + checkpoint installed");
        if (!OmniShotDetector::isAvailable())
            sceneDetectAction->setEnabled(false);
    }

    // ── Normalize Audio (AudioClip only) ────────────────────────────────
    QAction* normalizeAction = nullptr;
    QAction* audioGainAction = nullptr;
    QMenu*   audioStreamMenu = nullptr;   // "Audio Stream ▸" — multi-track sources
    if (auto* ac = dynamic_cast<AudioClip*>(clip)) {
        normalizeAction = menu.addAction("Normalize Audio...");
        audioGainAction = menu.addAction("Audio Gain...");

        // Offer a stream picker only when the source actually has more than
        // one audio stream (multicam / camera scratch+lav / OBS multi-track).
        const auto streams = AudioFile::enumerateAudioStreams(utf8ToPath(ac->mediaPath()));
        if (streams.size() > 1) {
            audioStreamMenu = menu.addMenu("Audio Stream");
            const int current = ac->audioStreamIndex();
            QAction* autoAct = audioStreamMenu->addAction(tr("Auto (best)"));
            autoAct->setCheckable(true);
            autoAct->setChecked(current < 0);
            autoAct->setData(-1);
            for (const auto& s : streams) {
                QAction* a = audioStreamMenu->addAction(audioStreamLabel(s));
                a->setCheckable(true);
                a->setChecked(current == s.ordinal);
                a->setData(s.ordinal);
            }
        }
    }

    // ── Rename ──────────────────────────────────────────────────────────
    QAction* renameAction = menu.addAction("Rename...");

    menu.addSeparator();

    // ── Label Color ─────────────────────────────────────────────────────
    QMenu* colorMenu = menu.addMenu("Label Color");
    struct LabelColor { const char* name; uint32_t rgba; };
    static const LabelColor kLabelColors[] = {
        {"Default",     0xFF888888},
        {"Violet",      0xFF9966CC},
        {"Cerulean",    0xFF4A90D9},
        {"Forest",      0xFF4A9B4A},
        {"Rose",        0xFFCC6699},
        {"Mango",       0xFFCC9933},
        {"Lavender",    0xFFBB88DD},
        {"Caribbean",   0xFF33CCAA},
        {"Iris",        0xFF6666CC},
        {"Custom...",   0x00000000},
    };
    std::vector<QAction*> colorActions;
    for (const auto& lc : kLabelColors) {
        QAction* a = colorMenu->addAction(lc.name);
        if (lc.rgba != 0x00000000) {
            QPixmap px(12, 12);
            px.fill(QColor::fromRgba(lc.rgba));
            a->setIcon(QIcon(px));
        }
        colorActions.push_back(a);
    }

    menu.addSeparator();

    // ── Effect Copy/Paste ───────────────────────────────────────────────
    QAction* copyEffectsAction = menu.addAction("Copy Effects");
    copyEffectsAction->setEnabled(clip->effects().effectCount() > 0);
    QAction* pasteEffectsAction = menu.addAction("Paste Effects");
    pasteEffectsAction->setEnabled(m_effectClipboard && m_effectClipboard->effectCount() > 0);

    // ── Attributes Copy/Paste ───────────────────────────────────────────
    QAction* copyAttrsAction = menu.addAction("Copy Attributes");
    QAction* pasteAttrsAction = menu.addAction("Paste Attributes     Ctrl+Shift+V");
    pasteAttrsAction->setEnabled(m_attrClipboard.has_value());
    QAction* removeAttrsAction = menu.addAction("Remove Attributes...");
    bool hasSelectedEffects = false;
    for (const auto& sel : m_selection.clips()) {
        const Track* selectedTrack = m_timeline->track(sel.trackIndex);
        if (!selectedTrack) continue;
        const size_t selectedIndex = selectedTrack->findClipIndexById(sel.clipId);
        if (selectedIndex < selectedTrack->clipCount() && !selectedTrack->clip(selectedIndex)->effects().isEmpty())
            hasSelectedEffects = true;
    }
    removeAttrsAction->setEnabled(hasSelectedEffects);

    menu.addSeparator();

    // ── Reveal in Explorer / Project ────────────────────────────────────
    std::string clipMediaPath;
    if (auto* vc = dynamic_cast<VideoClip*>(clip))
        clipMediaPath = vc->mediaPath();
    else if (auto* ac = dynamic_cast<AudioClip*>(clip))
        clipMediaPath = ac->mediaPath();
    else if (auto* ic = dynamic_cast<ImageClip*>(clip))
        clipMediaPath = ic->mediaPath();

    QAction* revealExplorerAction = nullptr;
    QAction* revealProjectAction  = nullptr;
    QAction* relinkMediaAction    = nullptr;
    if (!clipMediaPath.empty()) {
        relinkMediaAction    = menu.addAction("Re-link Media...");
        revealExplorerAction = menu.addAction("Reveal in Explorer");
        revealProjectAction  = menu.addAction("Reveal in Project");
        menu.addSeparator();
    }

    // ── Properties ──────────────────────────────────────────────────────
    QAction* propsAction = menu.addAction("Properties...");

    // A track lock makes every clip-level mutation read-only. Copy, reveal,
    // open, and properties remain available for inspection. Mixed selections
    // containing a locked track do not silently mutate only their unlocked
    // subset.
    bool selectionTouchesLockedTrack = false;
    for (const auto& selected : m_selection.clips()) {
        const Track* selectedTrack = m_timeline->track(selected.trackIndex);
        if (selectedTrack && selectedTrack->isLocked()) {
            selectionTouchesLockedTrack = true;
            break;
        }
    }
    if (selectionTouchesLockedTrack) {
        cutAction->setEnabled(false);
        deleteAction->setEnabled(false);
        rippleDeleteAction->setEnabled(false);
        nestAction->setEnabled(false);
        colorMenu->setEnabled(false);
        pasteEffectsAction->setEnabled(false);
        pasteAttrsAction->setEnabled(false);
        removeAttrsAction->setEnabled(false);
    }
    if (track->isLocked()) {
        splitAction->setEnabled(false);
        enableAction->setEnabled(false);
        speedAction->setEnabled(false);
        renameAction->setEnabled(false);
        colorMenu->setEnabled(false);
        pasteEffectsAction->setEnabled(false);
        pasteAttrsAction->setEnabled(false);
        if (freezeFrameAction) freezeFrameAction->setEnabled(false);
        if (sceneDetectAction) sceneDetectAction->setEnabled(false);
        if (normalizeAction) normalizeAction->setEnabled(false);
        if (audioGainAction) audioGainAction->setEnabled(false);
        if (audioStreamMenu) audioStreamMenu->setEnabled(false);
        if (relinkMediaAction) relinkMediaAction->setEnabled(false);
    }

    // ── Execute ─────────────────────────────────────────────────────────
    QAction* chosen = menu.exec(globalPos.toPoint());
    if (!chosen) return;

    if (chosen == cutAction) {
        auto cmd = EditOperations::cutSelection(*m_timeline, m_selection, m_clipboard);
        if (cmd) {
            executeCommand(std::move(cmd));
            m_selection.clear();
            refreshTrackContents();
            emit selectionChanged();
        }
    }
    else if (chosen == copyAction) {
        EditOperations::copySelection(*m_timeline, m_selection, m_clipboard);
        copyAttributesFromSelection();
    }
    else if (chosen == pasteAction) {
        // paste applies while building: the gesture must open first.
        if (executeTimelineEditBuiltLive(m_commandStack, m_timeline, "Paste",
                [&] { return EditOperations::paste(*m_timeline, m_clipboard, m_playheadTick); })) {
            onScrollChanged();
            emit contentChanged();
            refreshTrackContents();
            // Sync playhead from the model (the command moves it to end
            // of pasted content as part of its undoable state).
            setPlayheadPosition(m_timeline->playheadPosition());
        }
    }
    else if (chosen == deleteAction) {
        auto cmd = EditOperations::deleteSelection(*m_timeline, m_selection);
        if (cmd) {
            m_selection.clear();
            executeCommand(std::move(cmd));
            refreshTrackContents();
            emit selectionChanged();
        }
    }
    else if (chosen == rippleDeleteAction) {
        auto cmd = EditOperations::rippleDelete(*m_timeline, m_selection);
        if (cmd) {
            m_selection.clear();
            executeCommand(std::move(cmd));
            refreshTrackContents();
            emit selectionChanged();
        }
    }
    else if (chosen == splitAction) {
        auto cmd = EditOperations::splitClip(*m_timeline, ref.trackIndex, ref.clipId, m_playheadTick);
        if (cmd) { executeCommand(std::move(cmd)); refreshTrackContents(); }
    }
    else if (chosen == enableAction) {
        if (m_commandStack) {
            Clip* c = clip;
            bool oldEnabled = c->isEnabled();
            bool newEnabled = !oldEnabled;
            m_commandStack->execute(std::make_unique<LambdaCommand>(
                newEnabled ? "Enable Clip" : "Disable Clip",
                [c, newEnabled, this]() {
                    c->setEnabled(newEnabled);
                    onScrollChanged();
                    emit contentChanged();
                },
                [c, oldEnabled, this]() {
                    c->setEnabled(oldEnabled);
                    onScrollChanged();
                    emit contentChanged();
                }));
        } else {
            clip->setEnabled(!clip->isEnabled());
        }
        onScrollChanged();
        emit contentChanged();
    }
    else if (chosen == nestAction) {
        bool ok = false;
        QString nestName = QInputDialog::getText(
            this, "Nest Clips", "Nested Sequence Name:",
            QLineEdit::Normal, "Nested Sequence", &ok);
        if (ok && !nestName.isEmpty()) {
            auto clips = m_selection.clips();
            emit nestSelectedClips(clips, nestName);
        }
    }
    else if (openNestedAction && chosen == openNestedAction) {
        // The menu ran its own event loop. The clip or its cached index may
        // have been replaced, so find the original child by identity again.
        if (const auto* project = m_timeline ? m_timeline->owningProject() : nullptr) {
            for (size_t i = 0; i < project->sequenceCount(); ++i) {
                if (project->sequence(i)->id() == nestedId) {
                    emit openNestedSequence(i);
                    break;
                }
            }
        }
    }
    else if (chosen == speedAction) {
        QDialog dlg(this);
        dlg.setWindowTitle("Speed/Duration");
        dlg.setMinimumWidth(320);

        auto* layout = new QVBoxLayout(&dlg);
        auto* form = new QFormLayout;

        auto* speedSpin = new QDoubleSpinBox;
        speedSpin->setRange(1.0, 10000.0);
        speedSpin->setDecimals(0);
        speedSpin->setSingleStep(25);
        speedSpin->setSuffix(" %");
        speedSpin->setValue(clip->speed() * 100.0);
        form->addRow("Speed:", speedSpin);

        // Duration display (read-only)
        int64_t durTicks = clip->duration();

        // Auto-select the speed value so the user can type immediately
        speedSpin->setFocus();
        speedSpin->selectAll();
        QTimer::singleShot(0, &dlg, [speedSpin]() {
            speedSpin->setFocus();
            speedSpin->selectAll();
        });
        double durSecs = ticksToSeconds(durTicks);
        auto* durationLabel = new QLabel;
        durationLabel->setText(QString("%1:%2:%3")
            .arg(static_cast<int>(durSecs) / 3600, 2, 10, QChar('0'))
            .arg((static_cast<int>(durSecs) % 3600) / 60, 2, 10, QChar('0'))
            .arg(static_cast<int>(durSecs) % 60, 2, 10, QChar('0')));
        form->addRow("Duration:", durationLabel);

        // Update duration label when speed changes
        int64_t origDur = durTicks;
        double origSpeed = clip->speed();
        QObject::connect(speedSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
            [&](double pct) {
                double newSpeed = pct / 100.0;
                if (newSpeed <= 0.0) newSpeed = 0.01;
                int64_t newDur = static_cast<int64_t>(std::llround(origDur * origSpeed / newSpeed));
                if (newDur < kMinClipDuration) newDur = kMinClipDuration;
                double newSecs = ticksToSeconds(newDur);
                durationLabel->setText(QString("%1:%2:%3")
                    .arg(static_cast<int>(newSecs) / 3600, 2, 10, QChar('0'))
                    .arg((static_cast<int>(newSecs) % 3600) / 60, 2, 10, QChar('0'))
                    .arg(static_cast<int>(newSecs) % 60, 2, 10, QChar('0')));
            });

        auto* pitchCheck = new QCheckBox("Maintain Audio Pitch");
        pitchCheck->setChecked(clip->maintainPitch());
        pitchCheck->setToolTip(
            "When checked, audio pitch is preserved at any speed (like Premiere Pro).\n"
            "When unchecked, pitch changes naturally with speed (chipmunk/slow effect).");
        form->addRow(pitchCheck);

        auto* interpolationCombo = new QComboBox;
        interpolationCombo->setObjectName(
            QStringLiteral("speedTimeInterpolationCombo"));
        interpolationCombo->addItem("Frame Sampling");
        interpolationCombo->addItem("Frame Blending");
        interpolationCombo->addItem("Optical Flow");
        interpolationCombo->setCurrentIndex(
            static_cast<int>(clip->timeInterpolation()));
        form->addRow("Time Interpolation:", interpolationCombo);

        layout->addLayout(form);

        auto* buttons = new QDialogButtonBox(
            QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

        if (dlg.exec() == QDialog::Accepted) {
            double pct = speedSpin->value();
            double newSpeed = pct / 100.0;
            if (newSpeed <= 0.0) newSpeed = 0.01;
            struct SpeedChange {
                Clip*             clip{nullptr};
                double            oldSpeed{1.0};
                int64_t           oldDuration{0};
                int64_t           newDuration{0};
                bool              oldMaintainPitch{true};
                TimeInterpolation oldInterpolation{TimeInterpolation::FrameSampling};
            };

            // The context menu preserves an existing multi-selection. Resolve
            // every selected clip and calculate its duration from its own
            // current speed/duration pair, just as the single-clip path does.
            std::vector<SpeedChange> changes;
            changes.reserve(m_selection.count());
            for (const auto& selectedRef : m_selection.clips()) {
                Track* selectedTrack = m_timeline->track(selectedRef.trackIndex);
                if (!selectedTrack) continue;
                const size_t selectedIndex =
                    selectedTrack->findClipIndexById(selectedRef.clipId);
                if (selectedIndex >= selectedTrack->clipCount()) continue;

                Clip* selectedClip = selectedTrack->clip(selectedIndex);
                if (!selectedClip) continue;

                SpeedChange change;
                change.clip = selectedClip;
                change.oldSpeed = selectedClip->speed();
                change.oldDuration = selectedClip->duration();
                change.oldMaintainPitch = selectedClip->maintainPitch();
                change.oldInterpolation = selectedClip->timeInterpolation();
                change.newDuration = static_cast<int64_t>(std::llround(
                    change.oldDuration * change.oldSpeed / newSpeed));
                change.newDuration = std::max(change.newDuration, kMinClipDuration);

                // Clamp each changed clip independently to the next clip on
                // its track so a slower speed cannot introduce an overlap.
                for (size_t i = selectedIndex + 1;
                     i < selectedTrack->clipCount(); ++i) {
                    const Clip* next = selectedTrack->clip(i);
                    if (next && next->timelineIn() > selectedClip->timelineIn()) {
                        const int64_t maxDuration =
                            next->timelineIn() - selectedClip->timelineIn();
                        if (change.newDuration > maxDuration &&
                            maxDuration >= kMinClipDuration) {
                            change.newDuration = maxDuration;
                        }
                        break;
                    }
                }

                changes.push_back(change);
            }

            if (changes.empty()) return;

            const bool newMaintainPitch = pitchCheck->isChecked();
            const TimeInterpolation newInterpolation =
                static_cast<TimeInterpolation>(interpolationCombo->currentIndex());

            auto applyChanges = [changes, newSpeed, newMaintainPitch,
                                 newInterpolation, this]() {
                for (const auto& change : changes) {
                    change.clip->setSpeed(newSpeed);
                    change.clip->setDuration(change.newDuration);
                    change.clip->setMaintainPitch(newMaintainPitch);
                    change.clip->setTimeInterpolation(newInterpolation);
                }
                onScrollChanged();
                emit contentChanged();
            };
            auto restoreChanges = [changes, this]() {
                for (const auto& change : changes) {
                    change.clip->setSpeed(change.oldSpeed);
                    change.clip->setDuration(change.oldDuration);
                    change.clip->setMaintainPitch(change.oldMaintainPitch);
                    change.clip->setTimeInterpolation(change.oldInterpolation);
                }
                onScrollChanged();
                emit contentChanged();
            };

            if (m_commandStack) {
                m_commandStack->execute(std::make_unique<LambdaCommand>(
                    changes.size() > 1 ? "Change Clip Speeds"
                                       : "Change Speed/Duration",
                    std::move(applyChanges), std::move(restoreChanges)));
            } else {
                applyChanges();
            }
        }
    }
    else if (freezeFrameAction && chosen == freezeFrameAction) {
        // Split at playhead, then set the right half's speed to 0 (frame hold)
        if (m_playheadTick > clip->timelineIn() && m_playheadTick < clip->timelineOut()) {
            auto splitCmd = EditOperations::splitClip(
                *m_timeline, ref.trackIndex, ref.clipId, m_playheadTick);
            if (splitCmd) {
                executeCommand(std::move(splitCmd));
                // Find the new right-side clip (starts at playhead)
                auto* freezeTrack = m_timeline->track(ref.trackIndex);
                if (freezeTrack) {
                    for (size_t ci = 0; ci < freezeTrack->clipCount(); ++ci) {
                        auto* c = freezeTrack->clip(ci);
                        if (c && c->timelineIn() == m_playheadTick) {
                            c->setSpeed(0.0);
                            // Default freeze duration: 2 seconds
                            c->setDuration(96000);
                            break;
                        }
                    }
                }
                refreshTrackContents();
                emit contentChanged();
            }
        }
    }
    else if (sceneDetectAction && chosen == sceneDetectAction) {
        auto* vc = dynamic_cast<VideoClip*>(clip);
        if (vc && !vc->mediaPath().empty()) {
            // Determine source frame range to scan.
            // The clip may be trimmed, so only scan the visible portion.
            VideoDecoder probe;
            if (!probe.open(vc->mediaPath(), true)) {
                QMessageBox::warning(this, "Scene Detection",
                    QString("Cannot open media: %1").arg(QString::fromStdString(probe.lastError())));
            } else {
                const auto& vinfo = probe.info();
                const auto first = mapTickToSourceFrame(*vc, vc->timelineIn(), &vinfo);
                const auto last = mapTickToSourceFrame(*vc, vc->timelineOut(), &vinfo);
                const double fps = first.fps;
                // sourceIn is already a source offset. Scale only the clip's elapsed time.
                const int64_t startFrame = std::max<int64_t>(0, static_cast<int64_t>(
                    std::floor(std::min(first.position, last.position))));
                const int64_t endFrame = std::max<int64_t>(startFrame + 1, static_cast<int64_t>(
                    std::ceil(std::max(first.position, last.position))));
                const auto media = vc->mediaPath();
                const auto capturedTimeline = m_timeline;
                const auto capturedClipId = ref.clipId;
                probe.close();

                // Threshold dialog
                bool ok = false;
                double threshold = QInputDialog::getDouble(
                    this, "Detect Scene Cuts",
                    "Sensitivity threshold (lower = more cuts):",
                    27.0, 1.0, 200.0, 1, &ok);
                if (!ok) return;

                // Progress dialog
                auto* progress = new QProgressDialog("Detecting scene cuts...", "Cancel", 0, 100, this);
                progress->setWindowModality(Qt::WindowModal);
                progress->setMinimumDuration(0);
                progress->setValue(0);

                auto detector = std::make_shared<OmniShotDetector>();

                // Use a timer to poll progress from the worker thread
                auto* pollTimer = new QTimer(progress);
                pollTimer->setSingleShot(true);
                struct PollState {
                    std::atomic<float> percent{0.0f};
                    std::atomic<bool>  done{false};
                    std::atomic<bool>  errored{false};
                    std::string        errorMsg;
                    std::vector<DetectedCut> cuts;
                    std::mutex         mutex;
                };
                auto state = std::make_shared<PollState>();
                connect(progress, &QProgressDialog::canceled, progress, [detector]() { detector->cancel(); });

                detector->detectAsync(
                    media, startFrame, endFrame,
                    static_cast<float>(threshold),
                    // onProgress (worker thread)
                    [state](float pct, int64_t /*frame*/, int64_t /*total*/) {
                        state->percent.store(pct);
                    },
                    // onComplete (worker thread)
                    [state](std::vector<DetectedCut> cuts) {
                        std::lock_guard lock(state->mutex);
                        state->cuts = std::move(cuts);
                        state->done.store(true);
                    },
                    // onError (worker thread)
                    [state](std::string msg) {
                        std::lock_guard lock(state->mutex);
                        state->errorMsg = std::move(msg);
                        state->errored.store(true);
                        state->done.store(true);
                    }
                );

                connect(pollTimer, &QTimer::timeout, this,
                    [this, progress = QPointer<QProgressDialog>(progress), pollTimer, state,
                     capturedClipId, capturedTimeline, media, first, last, fps]()
                {
                    if (m_destroying.load(std::memory_order_acquire)) { pollTimer->stop(); return; }
                    // Update progress bar
                    if (!state->done.load()) {
                        if (!progress->wasCanceled())
                            progress->setValue(std::min(99, static_cast<int>(state->percent.load() * 100.0f)));
                        if (progress) pollTimer->start();
                        return;
                    }

                    const bool cancelled = progress->wasCanceled();
                    progress->close();
                    progress->deleteLater();
                    if (cancelled || m_timeline != capturedTimeline) return;

                    if (state->errored.load()) {
                        std::string errMsg;
                        { std::lock_guard lock(state->mutex); errMsg = state->errorMsg; }
                        QMessageBox::warning(this, "Scene Detection",
                            QString("Detection failed: %1").arg(QString::fromStdString(errMsg)));
                        return;
                    }

                    std::vector<DetectedCut> cuts;
                    { std::lock_guard lock(state->mutex); cuts = std::move(state->cuts); }

                    if (cuts.empty()) {
                        QMessageBox::information(this, "Scene Detection",
                            "No scene cuts detected.");
                        return;
                    }

                    // Confirm with user
                    auto reply = QMessageBox::question(this, "Scene Detection",
                        QString("%1 scene cut(s) detected.\n\nSplit clip at all detected cuts?")
                            .arg(cuts.size()),
                        QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
                    if (reply != QMessageBox::Yes) return;

                    // Build a compound command that splits the clip at each cut point.
                    // Split right-to-left so earlier split positions stay valid.
                    std::sort(cuts.begin(), cuts.end(), [reverse = first.position > last.position](const DetectedCut& a, const DetectedCut& b) {
                        return reverse ? a.frameNumber < b.frameNumber : a.frameNumber > b.frameNumber;
                    });

                    // Convert cut frame numbers to timeline ticks
                    // cutSourceTick = sourceIn offset in ticks for this frame
                    // splitTimeline = clipTimelineIn + (cutSourceTick - clipSourceIn) / speed
                    // Detection ran in the background and the user then
                    // answered a dialog: the clip may have been deleted,
                    // moved, or its track index shifted since the menu
                    // opened. Re-find it by id and read its CURRENT position.
                    size_t videoTrackIdx = SIZE_MAX;
                    const VideoClip* videoClip = nullptr;
                    if (m_timeline && m_timeline == capturedTimeline) {
                        for (size_t ti = 0; ti < m_timeline->trackCount() && !videoClip; ++ti) {
                            Track* t = m_timeline->track(ti);
                            if (!t) continue;
                            const size_t ci = t->findClipIndexById(capturedClipId);
                            if (ci < t->clipCount()) {
                                videoClip = dynamic_cast<const VideoClip*>(t->clip(ci));
                                videoTrackIdx = ti;
                            }
                        }
                    }
                    if (!videoClip) {
                        QMessageBox::information(this, "Scene Detection",
                            "The clip was removed before the cuts could be applied.");
                        return;
                    }
                    if (videoClip->mediaPath() != media || m_timeline->track(videoTrackIdx)->isLocked()
                        || !m_commandStack) return;
                    const int64_t liveTimelineIn = videoClip->timelineIn();
                    const int64_t liveTimelineOut = videoClip->timelineOut();
                    const auto sourceAt = [videoClip, fps](int64_t tick) {
                        return ticksToSeconds(unclampedSourceTick(*videoClip, tick)) * fps;
                    };
                    if (std::abs(sourceAt(liveTimelineIn) - first.position) > 1e-6
                        || std::abs(sourceAt(liveTimelineOut) - last.position) > 1e-6) return;

                    auto compound = std::make_unique<CompoundCommand>("Detect Scene Cuts");

                    // The audio partner is the clip LINKED to this video
                    // (same linkId). Clips imported before linking existed
                    // fall back to same media file AND same start; matching
                    // the path alone split an unrelated copy of the file
                    // elsewhere in the sequence.
                    size_t audioTrackIdx = SIZE_MAX;
                    uint64_t audioClipId = 0;
                    for (size_t ai = 0; ai < m_timeline->trackCount() && !audioClipId; ++ai) {
                        Track* at = m_timeline->track(ai);
                        if (!at || at->type() != TrackType::Audio) continue;
                        for (size_t aci = 0; aci < at->clipCount(); ++aci) {
                            auto* ac = dynamic_cast<AudioClip*>(at->clip(aci));
                            if (!ac) continue;
                            const bool linked = videoClip->linkId() != 0
                                && ac->linkId() == videoClip->linkId();
                            const bool legacyPair = videoClip->linkId() == 0
                                && ac->mediaPath() == videoClip->mediaPath()
                                && ac->timelineIn() == liveTimelineIn;
                            if (linked || legacyPair) {
                                if (at->isLocked()) return;
                                audioTrackIdx = ai;
                                audioClipId = ac->id();
                                break;
                            }
                        }
                    }

                    // We need the current clip ID after each split.
                    // Since splitClip trims the original (left) and adds a new right clip,
                    // splitting right-to-left means we always split the same original clip.
                    uint64_t currentClipId = capturedClipId;

                    // Resolve all positions before any split replaces the source clip.
                    std::vector<int64_t> splits;
                    for (const auto& cut : cuts) {
                        int64_t lo = liveTimelineIn, hi = liveTimelineOut;
                        while (lo < hi) {
                            const auto mid = lo + (hi - lo) / 2;
                            const auto position = sourceAt(mid);
                            const bool before = first.position > last.position
                                ? position >= cut.frameNumber : position < cut.frameNumber;
                            if (before) lo = mid + 1;
                            else hi = mid;
                        }
                        if (lo > liveTimelineIn && lo < liveTimelineOut && (splits.empty() || splits.back() != lo))
                            splits.push_back(lo);
                    }
                    for (const auto splitTick : splits) {

                        auto splitCmd = EditOperations::splitClip(
                            *m_timeline, videoTrackIdx, currentClipId, splitTick);
                        if (splitCmd) {
                            splitCmd->execute();
                            compound->addExecuted(std::move(splitCmd));
                        } else continue;
                        // Also split linked audio at the same timeline position
                        if (audioTrackIdx != SIZE_MAX && audioClipId != 0) {
                            auto audioSplit = EditOperations::splitClip(
                                *m_timeline, audioTrackIdx, audioClipId, splitTick);
                            if (audioSplit) {
                                audioSplit->execute();
                                compound->addExecuted(std::move(audioSplit));
                            }
                        }
                    }

                    if (compound->size() > 0) {
                        // All sub-commands already executed; push compound to undo stack
                        m_commandStack->pushWithoutExecute(std::move(compound));
                        refreshTrackContents();
                        emit contentChanged();
                    }
                });

                pollTimer->start(50); // 20 fps progress updates
            }
        }
    }
    else if (normalizeAction && chosen == normalizeAction) {
        showAudioGainDialog(clip, AudioGainNormalizeMax);
    }
    else if (audioGainAction && chosen == audioGainAction) {
        showAudioGainDialog(clip);
    }
    else if (audioStreamMenu && audioStreamMenu->actions().contains(chosen)) {
        auto* ac = dynamic_cast<AudioClip*>(clip);
        if (ac && chosen->data().isValid()) {
            const int newVal = chosen->data().toInt();
            const int oldVal = ac->audioStreamIndex();
            if (newVal != oldVal) {
                const uint64_t clipId = ac->id();
                // contentChanged() rebuilds the audio sources (via the
                // workspace's invalidateAudioSources); invalidateClipWaveform
                // re-decodes the waveform for the newly chosen stream.
                auto applyStream = [this, ac, clipId](int ord) {
                    ac->setAudioStreamIndex(ord);
                    invalidateClipWaveform(clipId);
                    onScrollChanged();
                    emit contentChanged();
                };
                if (m_commandStack) {
                    m_commandStack->execute(std::make_unique<LambdaCommand>(
                        "Change audio stream",
                        [applyStream, newVal]() { applyStream(newVal); },
                        [applyStream, oldVal]() { applyStream(oldVal); }));
                } else {
                    applyStream(newVal);
                }
            }
        }
    }
    else if (chosen == renameAction) {
        bool ok = false;
        QString newName = QInputDialog::getText(
            this, "Rename Clip", "Clip name:",
            QLineEdit::Normal,
            QString::fromStdString(clip->label()), &ok);
        if (ok) {
            if (m_commandStack) {
                Clip* c = clip;
                std::string oldLabel = c->label();
                std::string newNameStd = newName.toStdString();
                m_commandStack->execute(std::make_unique<LambdaCommand>(
                    "Rename Clip",
                    [c, newNameStd, this]() {
                        c->setLabel(newNameStd);
                        onScrollChanged();
                    },
                    [c, oldLabel, this]() {
                        c->setLabel(oldLabel);
                        onScrollChanged();
                    }));
            } else {
                clip->setLabel(newName.toStdString());
            }
            onScrollChanged();
        }
    }
    else if (chosen == propsAction) {
        // The workspace shows this clip in the Properties panel.
        emit clipPropertiesRequested(ref.trackIndex, idx);
    }
    else if (revealExplorerAction && chosen == revealExplorerAction) {
        QString path = QFileInfo(QString::fromStdString(clipMediaPath)).absoluteFilePath();
        QProcess::startDetached("explorer", { "/select,", QDir::toNativeSeparators(path) });
    }
    else if (revealProjectAction && chosen == revealProjectAction) {
        emit revealInProjectBin(QString::fromStdString(clipMediaPath));
    }
    else if (relinkMediaAction && chosen == relinkMediaAction) {
        const QString oldPath = QString::fromStdString(clipMediaPath);
        QFileInfo oldInfo(oldPath);
        QString startDir = oldInfo.absolutePath();
        if (startDir.isEmpty() || !QDir(startDir).exists())
            startDir = QDir::homePath();

        const QString newPath = QFileDialog::getOpenFileName(
            this, tr("Re-link Media - %1").arg(oldInfo.fileName()), startDir,
            QStringLiteral("Media Files (*.mp4 *.m4v *.mkv *.avi *.mov *.webm "
                           "*.ts *.mts *.m2ts *.mpg *.mpeg *.wmv *.flv *.mxf "
                           "*.gif *.png *.jpg *.jpeg *.bmp *.tga *.webp *.tif "
                           "*.tiff *.avif *.jxl *.wav *.mp3 *.flac *.ogg *.aac "
                           "*.m4a *.opus *.wma *.aif *.aiff);;All Files (*.*)"));
        if (!newPath.isEmpty() && newPath != oldPath)
            emit mediaRelinkRequested(oldPath, newPath);
    }
    else if (chosen == copyEffectsAction) {
        m_effectClipboard = clip->effects().clone();
    }
    else if (chosen == pasteEffectsAction) {
        if (m_effectClipboard && m_effectClipboard->effectCount() > 0) {
            // Paste cloned effects onto all selected clips
            for (const auto& sel : m_selection.clips()) {
                Track* st = m_timeline->track(sel.trackIndex);
                if (!st) continue;
                size_t si = st->findClipIndexById(sel.clipId);
                if (si >= st->clipCount()) continue;
                Clip* target = st->clip(si);
                // Drain the clone.  (Counting up while removing from the
                // front stopped halfway and pasted only half the effects.)
                auto cloned = m_effectClipboard->clone();
                while (!cloned->isEmpty())
                    target->effects().addEffect(cloned->removeEffect(0));
            }
            onScrollChanged();
            emit contentChanged();
        }
    }
    else if (chosen == copyAttrsAction) {
        copyAttributesFromSelection();
    }
    else if (chosen == pasteAttrsAction) {
        showPasteAttributesDialog();
    }
    else if (chosen == removeAttrsAction) {
        showRemoveAttributesDialog();
    }
    else {
        // Check label colors
        for (size_t ci = 0; ci < colorActions.size(); ++ci) {
            if (chosen == colorActions[ci]) {
                uint32_t rgba = kLabelColors[ci].rgba;
                if (rgba == 0x00000000) {
                    // Custom color picker
                    QColor current = QColor::fromRgba(clip->color());
                    QColor picked = QColorDialog::getColor(current, this, "Label Color");
                    if (picked.isValid()) {
                        rgba = picked.rgba();
                        clip->setColor(rgba);
                        // Apply to all selected clips
                        for (const auto& sel : m_selection.clips()) {
                            Track* st = m_timeline->track(sel.trackIndex);
                            if (!st) continue;
                            size_t si = st->findClipIndexById(sel.clipId);
                            if (si < st->clipCount())
                                st->clip(si)->setColor(rgba);
                        }
                        onScrollChanged();
                    }
                } else {
                    // Preset color — apply to all selected clips
                    for (const auto& sel : m_selection.clips()) {
                        Track* st = m_timeline->track(sel.trackIndex);
                        if (!st) continue;
                        size_t si = st->findClipIndexById(sel.clipId);
                        if (si < st->clipCount())
                            st->clip(si)->setColor(rgba);
                    }
                    onScrollChanged();
                }
                break;
            }
        }
    }
}

void TimelinePanel::showEmptyAreaContextMenu(const QPointF& globalPos, size_t trackIndex)
{
    QMenu menu(this);

    QAction* pasteAction = menu.addAction("Paste");
    pasteAction->setEnabled(!m_clipboard.empty());

    menu.addSeparator();

    QAction* addVideoTrack = menu.addAction("Add Video Track");
    QAction* addAudioTrack = menu.addAction("Add Audio Track");
    QAction* addDividerTrack = menu.addAction("Add Divider Track");

    menu.addSeparator();

    QAction* selectAll = menu.addAction("Select All          Ctrl+A");

    QAction* chosen = menu.exec(globalPos.toPoint());
    if (!chosen) return;

    if (chosen == pasteAction) {
        // paste applies while building: the gesture must open first.
        if (executeTimelineEditBuiltLive(m_commandStack, m_timeline, "Paste",
                [&] { return EditOperations::paste(*m_timeline, m_clipboard, m_playheadTick); })) {
            onScrollChanged();
            emit contentChanged();
            refreshTrackContents();
            // Sync playhead from the model (the command moves it to end
            // of pasted content as part of its undoable state).
            setPlayheadPosition(m_timeline->playheadPosition());
        }
    }
    else if (chosen == addVideoTrack) {
        emit addTrackAbove(trackIndex, true);
    }
    else if (chosen == addAudioTrack) {
        emit addTrackBelow(trackIndex < SIZE_MAX ? trackIndex + 1 : 0, false);
    }
    else if (chosen == addDividerTrack) {
        if (m_timeline) {
            size_t insertAt = (trackIndex < SIZE_MAX)
                                  ? trackIndex + 1
                                  : m_timeline->trackCount();
            addDividerUndoable(insertAt);
        }
    }
    else if (chosen == selectAll) {
        if (m_timeline) {
            m_selection.selectAll(*m_timeline);
            emit selectionChanged();
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
//  Paste Attributes dialog (Premiere Pro-style with persistent checkbox state)
// ═════════════════════════════════════════════════════════════════════════════

void TimelinePanel::showRemoveAttributesDialog()
{
    if (!m_timeline || m_selection.clips().empty()) return;
    const auto selected = m_selection.clips();
    std::map<EffectType, size_t> counts;
    for (const auto& ref : selected) {
        const Track* track = m_timeline->track(ref.trackIndex);
        if (!track) continue;
        if (track->isLocked()) return;
        const size_t index = track->findClipIndexById(ref.clipId);
        if (index >= track->clipCount()) continue;
        const auto& effects = track->clip(index)->effects();
        for (size_t i = 0; i < effects.effectCount(); ++i) ++counts[effects.effect(i).effectType()];
    }
    if (counts.empty()) return;

    QDialog dialog(this);
    dialog.setWindowTitle("Remove Attributes");
    dialog.setMinimumWidth(340);
    auto* layout = new QVBoxLayout(&dialog);
    auto* label = new QLabel("Choose effects to remove from the selected clips.\n"
                            "All instances of each checked effect will be removed.", &dialog);
    label->setWordWrap(true);
    layout->addWidget(label);
    auto* scroll = new QScrollArea(&dialog);
    scroll->setWidgetResizable(true);
    auto* contents = new QWidget(scroll);
    auto* effectsLayout = new QVBoxLayout(contents);
    std::map<EffectType, QCheckBox*> checks;
    for (const auto& [type, count] : counts) {
        auto* check = new QCheckBox(QStringLiteral("%1 (%2)")
            .arg(QString::fromUtf8(effectTypeName(type))).arg(count), contents);
        check->setObjectName(QStringLiteral("removeAttrEffect_%1").arg(static_cast<int>(type)));
        check->setChecked(true);
        effectsLayout->addWidget(check);
        checks[type] = check;
    }
    effectsLayout->addStretch();
    scroll->setWidget(contents);
    layout->addWidget(scroll);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    buttons->button(QDialogButtonBox::Ok)->setText("Remove");
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    dialog.resize(380, std::min(450, 150 + static_cast<int>(counts.size()) * 30));
    if (dialog.exec() != QDialog::Accepted || !m_timeline) return;

    std::set<EffectType> removeTypes;
    for (const auto& [type, check] : checks) if (check->isChecked()) removeTypes.insert(type);
    auto command = std::make_unique<CompoundCommand>("Remove Attributes");
    for (const auto& ref : selected) {
        Track* track = m_timeline->track(ref.trackIndex);
        if (!track) continue;
        if (track->isLocked()) return;
        const size_t index = track->findClipIndexById(ref.clipId);
        if (index >= track->clipCount()) continue;
        auto& effects = track->clip(index)->effects();
        // Remove backwards so earlier indices remain valid; undo restores
        // the original objects, including masks, keyframes and effect IDs.
        for (size_t i = effects.effectCount(); i-- > 0;)
            if (removeTypes.contains(effects.effect(i).effectType()))
                command->addCommand(std::make_unique<RemoveEffectCommand>(&effects, i));
    }
    if (command->size() == 0) return;
    if (m_commandStack) executeCommand(std::move(command));
    else {
        command->execute();
        onScrollChanged();
        emit contentChanged();
    }
    emit selectionChanged();
}

void TimelinePanel::showPasteAttributesDialog()
{
    if (!m_attrClipboard || !m_timeline) return;

    QDialog dlg(this);
    dlg.setWindowTitle("Paste Attributes");
    dlg.setMinimumWidth(260);

    auto* layout = new QVBoxLayout(&dlg);
    auto* label = new QLabel("Select attributes to paste:", &dlg);
    layout->addWidget(label);


    // Determine the type of the first selected clip
    bool isAudio = false, isVideo = false;
    if (!m_selection.clips().empty() && m_timeline) {
        const auto& sel = m_selection.clips()[0];
        Track* track = m_timeline->track(sel.trackIndex);
        if (track) {
            size_t idx = track->findClipIndexById(sel.clipId);
            if (idx < track->clipCount()) {
                Clip* clip = track->clip(idx);
                if (dynamic_cast<AudioClip*>(clip)) isAudio = true;
                if (dynamic_cast<VideoClip*>(clip) || dynamic_cast<ImageClip*>(clip) || dynamic_cast<SequenceClip*>(clip)) isVideo = true;
            }
        }
    }

    std::vector<QCheckBox*> checks;
    // Audio clips: only show volume, pan, and speed if present
    if (isAudio && !isVideo) {
        auto* chkVolume = new QCheckBox("Volume", &dlg);
        auto* chkPan    = new QCheckBox("Pan", &dlg);
        auto* chkSpeed  = new QCheckBox("Speed", &dlg);
        chkVolume->setEnabled(m_attrClipboard->audioVolume.has_value());
        chkPan->setEnabled(m_attrClipboard->audioPan.has_value());
        checks = { chkVolume, chkPan, chkSpeed };
        // Clamp mask to number of checkboxes
        int numChecks = static_cast<int>(checks.size());
        unsigned int mask = m_pasteAttrMask & ((1u << numChecks) - 1);
        for (int i = 0; i < numChecks; ++i) {
            checks[i]->setChecked((mask >> i) & 1);
            layout->addWidget(checks[i]);
        }
    } else if (isVideo) {
        // Video/image/sequence: show transform, speed
        auto* chkOpacity   = new QCheckBox("Opacity", &dlg);
        auto* chkPosX      = new QCheckBox("Position X", &dlg);
        auto* chkPosY      = new QCheckBox("Position Y", &dlg);
        auto* chkScaleX    = new QCheckBox("Scale X", &dlg);
        auto* chkScaleY    = new QCheckBox("Scale Y", &dlg);
        auto* chkRotation  = new QCheckBox("Rotation", &dlg);
        auto* chkSpeed     = new QCheckBox("Speed", &dlg);
        auto* chkSpeedRamp = new QCheckBox("Speed Ramp", &dlg);
        auto* chkTimeInterpolation = new QCheckBox("Time Interpolation", &dlg);
        // Premiere: masks belong to Opacity, so they paste with it.
        if (const size_t n = m_attrClipboard->opacityMasks.size(); n > 0)
            chkOpacity->setText(QStringLiteral("Opacity (+ %1 mask%2)")
                .arg(n).arg(n == 1 ? "" : "s"));
        checks = { chkOpacity, chkPosX, chkPosY, chkScaleX, chkScaleY,
                   chkRotation, chkSpeed, chkSpeedRamp, chkTimeInterpolation };
        int numChecks = static_cast<int>(checks.size());
        unsigned int mask = m_pasteAttrMask & ((1u << numChecks) - 1);
        for (int i = 0; i < numChecks; ++i) {
            checks[i]->setChecked((mask >> i) & 1);
            layout->addWidget(checks[i]);
        }
    } else {
        // Fallback: show all
        auto* chkOpacity   = new QCheckBox("Opacity", &dlg);
        auto* chkPosX      = new QCheckBox("Position X", &dlg);
        auto* chkPosY      = new QCheckBox("Position Y", &dlg);
        auto* chkScaleX    = new QCheckBox("Scale X", &dlg);
        auto* chkScaleY    = new QCheckBox("Scale Y", &dlg);
        auto* chkRotation  = new QCheckBox("Rotation", &dlg);
        auto* chkSpeed     = new QCheckBox("Speed", &dlg);
        auto* chkSpeedRamp = new QCheckBox("Speed Ramp", &dlg);
        auto* chkTimeInterpolation = new QCheckBox("Time Interpolation", &dlg);
        checks = { chkOpacity, chkPosX, chkPosY, chkScaleX, chkScaleY,
                   chkRotation, chkSpeed, chkSpeedRamp, chkTimeInterpolation };
        int numChecks = static_cast<int>(checks.size());
        unsigned int mask = m_pasteAttrMask & ((1u << numChecks) - 1);
        for (int i = 0; i < numChecks; ++i) {
            checks[i]->setChecked((mask >> i) & 1);
            layout->addWidget(checks[i]);
        }
    }

    // Effects (filters): one checkbox per copied effect, like Premiere.  They
    // are appended after each target's existing effects.  Not offered for an
    // audio-only paste (video effects don't apply to audio).
    std::vector<QCheckBox*> effectChecks;
    const EffectStack* copiedEffects = m_attrClipboard->effects.get();
    if (copiedEffects && !copiedEffects->isEmpty() && !(isAudio && !isVideo)) {
        auto* effectsLabel = new QLabel("Effects:", &dlg);
        layout->addWidget(effectsLabel);
        for (size_t ei = 0; ei < copiedEffects->effectCount(); ++ei) {
            auto* chk = new QCheckBox(
                QString::fromUtf8(copiedEffects->effect(ei).name()), &dlg);
            chk->setObjectName(QStringLiteral("pasteAttrEffect_%1").arg(ei));
            chk->setChecked(true);
            effectChecks.push_back(chk);
            layout->addWidget(chk);
        }
    }

    // Audio effects (Hologram Voice, EQ, Reverb…): one checkbox per copied
    // effect, appended after each target audio clip's own. Audio pastes only.
    std::vector<QCheckBox*> audioFxChecks;
    const audiofx::FxChain* copiedAudioFx = m_attrClipboard->audioFx.get();
    if (copiedAudioFx && !copiedAudioFx->empty() && isAudio && !isVideo) {
        layout->addWidget(new QLabel("Audio Effects:", &dlg));
        for (size_t ai = 0; ai < copiedAudioFx->size(); ++ai) {
            auto* chk = new QCheckBox(QString::fromUtf8(audiofx::processorDisplayName(
                audiofx::processorKindOf(copiedAudioFx->at(ai)))), &dlg);
            chk->setObjectName(QStringLiteral("pasteAttrAudioFx_%1").arg(ai));
            chk->setChecked(true);
            audioFxChecks.push_back(chk);
            layout->addWidget(chk);
        }
    }

    auto* buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

    if (dlg.exec() == QDialog::Accepted) {
        // Freeze the copied values into the command. Redo must not depend on
        // whatever the user may copy after this paste operation.
        const AttributesClipboard pastedAttributes = *m_attrClipboard;

        // Save checkbox state for next time (Premiere-style persistence)
        m_pasteAttrMask = 0;
        for (int i = 0; i < (int)checks.size(); ++i) {
            if (checks[i]->isChecked())
                m_pasteAttrMask |= (1 << i);
        }

        // Wrap paste attributes in an undoable command
        // Capture old property values for each modified clip
        struct AttrSnapshot {
            size_t trackIdx;
            uint64_t clipId;
            // Common
            float oldSpeed{1.0f};
            // Transform (video)
            float oldOpacity{1.0f};
            float oldPosX{0.0f}, oldPosY{0.0f};
            float oldScaleX{1.0f}, oldScaleY{1.0f};
            float oldRotation{0.0f};
            // Speed ramp
            KeyframeTrack<float> oldSpeedRamp{1.0f};
            TimeInterpolation oldTimeInterpolation{TimeInterpolation::FrameSampling};
            // Audio
            KeyframeTrack<float> oldVolume{1.0f};
            KeyframeTrack<float> oldPan{0.0f};
            // Effects present before the paste; undo removes all others.
            std::vector<uint64_t> oldEffectIds;
            // Clip masks present before the paste; undo removes all others.
            std::vector<uint64_t> oldMaskIds;
            // Audio clip's effect chain before the paste (null: not audio).
            std::shared_ptr<const audiofx::FxChain> oldAudioFx;
        };
        std::vector<AttrSnapshot> snapshots;

        std::vector<bool> effectStates;
        for (auto* ck : effectChecks) effectStates.push_back(ck->isChecked());
        // Append the checked copied effects to `target` (fresh clones each
        // time, so redo after undo works).  Visual clips only.
        auto pasteEffectsInto = [](Clip* target, const AttributesClipboard& attrs,
                                   const std::vector<bool>& states) {
            if (!attrs.effects || target->isAudio()) return;
            for (size_t ei = 0; ei < states.size() && ei < attrs.effects->effectCount(); ++ei)
                if (states[ei])
                    target->effects().addEffect(attrs.effects->effect(ei).cloneWithMasks());
        };
        std::vector<bool> audioFxStates;
        for (auto* ck : audioFxChecks) audioFxStates.push_back(ck->isChecked());
        const bool pastesAudioFx = std::find(audioFxStates.begin(), audioFxStates.end(), true)
                                   != audioFxStates.end();
        // Append the checked copied audio effects to an audio `target`
        // (fresh clones each time, so redo after undo works).
        auto pasteAudioFxInto = [](Clip* target, const AttributesClipboard& attrs,
                                   const std::vector<bool>& states) {
            auto* ac = dynamic_cast<AudioClip*>(target);
            if (!ac || !attrs.audioFx) return;
            for (size_t ai = 0; ai < states.size() && ai < attrs.audioFx->size(); ++ai)
                if (states[ai]) ac->audioFx().add(attrs.audioFx->at(ai).clone());
        };
        // Opacity checked on a visual paste → append copies of the source's
        // Opacity masks (fresh ids, so pasting twice never shares an id).
        const bool pasteOpacityMasks = !(isAudio && !isVideo)
            && !checks.empty() && checks[0]->isChecked()
            && !pastedAttributes.opacityMasks.empty();
        auto pasteMasksInto = [](Clip* target, const AttributesClipboard& attrs,
                                 bool enabled) {
            if (!enabled || target->isAudio()) return;
            for (OpacityMask mask : attrs.opacityMasks) {
                mask.maskId = allocateOpacityMaskId();
                mask.unassigned = false;
                target->masks().push_back(std::move(mask));
            }
        };

        // The loop below applies values before the command runs, so the
        // undo step must start here (the command then joins it).
        EditGesture pasteEdit;
        if (EditSession* edits = editSession(); edits && m_timeline)
            pasteEdit = EditGesture(*edits, "Paste Attributes", *m_timeline);

        for (const auto& sel : m_selection.clips()) {
            Track* st = m_timeline->track(sel.trackIndex);
            if (!st) continue;
            size_t si = st->findClipIndexById(sel.clipId);
            if (si >= st->clipCount()) continue;
            Clip* target = st->clip(si);

            AttrSnapshot snap;
            snap.trackIdx = sel.trackIndex;
            snap.clipId = sel.clipId;
            for (size_t ei = 0; ei < target->effects().effectCount(); ++ei)
                snap.oldEffectIds.push_back(target->effects().effect(ei).id());
            for (const auto& m : target->masks())
                snap.oldMaskIds.push_back(m.maskId);
            if (auto* audio = dynamic_cast<AudioClip*>(target))
                snap.oldAudioFx = std::make_shared<const audiofx::FxChain>(audio->audioFx().clone());

            if (isAudio && !isVideo) {
                if (auto* ac = dynamic_cast<AudioClip*>(target)) {
                    snap.oldVolume = ac->volume();
                    snap.oldPan = ac->pan();
                }
                snap.oldSpeed = target->speed();
            } else {
                snap.oldOpacity  = target->opacity().defaultValue();
                snap.oldPosX     = target->positionX().defaultValue();
                snap.oldPosY     = target->positionY().defaultValue();
                snap.oldScaleX   = target->scaleX().defaultValue();
                snap.oldScaleY   = target->scaleY().defaultValue();
                snap.oldRotation = target->rotation().defaultValue();
                snap.oldSpeed    = target->speed();
                snap.oldSpeedRamp = target->speedRamp();
                snap.oldTimeInterpolation = target->timeInterpolation();
            }
            snapshots.push_back(snap);

            // Apply new values
            if (isAudio && !isVideo) {
                if (checks.size() > 0 && checks[0]->isChecked()) {
                    if (auto* ac = dynamic_cast<AudioClip*>(target);
                        ac && pastedAttributes.audioVolume)
                        ac->volume() = *pastedAttributes.audioVolume;
                }
                if (checks.size() > 1 && checks[1]->isChecked()) {
                    if (auto* ac = dynamic_cast<AudioClip*>(target);
                        ac && pastedAttributes.audioPan)
                        ac->pan() = *pastedAttributes.audioPan;
                }
                if (checks.size() > 2 && checks[2]->isChecked()) {
                    target->setSpeed(pastedAttributes.speed);
                }
            } else {
                if (checks.size() > 0 && checks[0]->isChecked()) target->opacity()   = pastedAttributes.opacity;
                if (checks.size() > 1 && checks[1]->isChecked()) target->positionX() = pastedAttributes.posX;
                if (checks.size() > 2 && checks[2]->isChecked()) target->positionY() = pastedAttributes.posY;
                if (checks.size() > 3 && checks[3]->isChecked()) target->scaleX()    = pastedAttributes.scaleX;
                if (checks.size() > 4 && checks[4]->isChecked()) target->scaleY()    = pastedAttributes.scaleY;
                if (checks.size() > 5 && checks[5]->isChecked()) target->rotation()  = pastedAttributes.rotation;
                if (checks.size() > 6 && checks[6]->isChecked()) target->setSpeed(pastedAttributes.speed);
                if (checks.size() > 7 && checks[7]->isChecked()) target->speedRamp() = pastedAttributes.speedRamp;
                if (checks.size() > 8 && checks[8]->isChecked()) target->setTimeInterpolation(pastedAttributes.timeInterpolation);
            }
            // Effects are appended (not assigned), so they go through the
            // command's redo only — applying here too would paste them twice.
            if (!m_commandStack) {
                pasteEffectsInto(target, pastedAttributes, effectStates);
                pasteMasksInto(target, pastedAttributes, pasteOpacityMasks);
                pasteAudioFxInto(target, pastedAttributes, audioFxStates);
            }
        }
        if (!m_commandStack) {
            onScrollChanged();
            emit contentChanged();
            // Clip audio effects are baked into the playback buffers.
            if (pastesAudioFx) emit trackAudioFxChanged();
        }

        // Wrap the entire operation in a LambdaCommand for undo/redo.
        // executeCommand records it from before/after copies when an edit
        // session exists — the lambda's own undo only resets default values
        // and would leave pasted keyframes behind.
        if (m_commandStack) {
            executeCommand(std::make_unique<LambdaCommand>(
                "Paste Attributes",
                [this, snapshots, pastedAttributes, checks_states = [&]() {
                    std::vector<bool> states;
                    for (auto* ck : checks) states.push_back(ck->isChecked());
                    return states;
                }(), isAudio, isVideo, effectStates, pasteEffectsInto,
                 pasteOpacityMasks, pasteMasksInto, audioFxStates, pasteAudioFxInto,
                 pastesAudioFx]() {
                    if (m_destroying.load(std::memory_order_acquire)) return;
                    // Redo: re-apply the values captured by this command.
                    if (!m_timeline) return;
                    for (const auto& snap : snapshots) {
                        Track* st = m_timeline->track(snap.trackIdx);
                        if (!st) continue;
                        size_t si = st->findClipIndexById(snap.clipId);
                        if (si >= st->clipCount()) continue;
                        Clip* target = st->clip(si);
                        if (isAudio && !isVideo) {
                            if (checks_states.size() > 0 && checks_states[0]) {
                                if (auto* ac = dynamic_cast<AudioClip*>(target);
                                    ac && pastedAttributes.audioVolume)
                                    ac->volume() = *pastedAttributes.audioVolume;
                            }
                            if (checks_states.size() > 1 && checks_states[1]) {
                                if (auto* ac = dynamic_cast<AudioClip*>(target);
                                    ac && pastedAttributes.audioPan)
                                    ac->pan() = *pastedAttributes.audioPan;
                            }
                            if (checks_states.size() > 2 && checks_states[2])
                                target->setSpeed(pastedAttributes.speed);
                        } else {
                            if (checks_states.size() > 0 && checks_states[0]) target->opacity()   = pastedAttributes.opacity;
                            if (checks_states.size() > 1 && checks_states[1]) target->positionX() = pastedAttributes.posX;
                            if (checks_states.size() > 2 && checks_states[2]) target->positionY() = pastedAttributes.posY;
                            if (checks_states.size() > 3 && checks_states[3]) target->scaleX()    = pastedAttributes.scaleX;
                            if (checks_states.size() > 4 && checks_states[4]) target->scaleY()    = pastedAttributes.scaleY;
                            if (checks_states.size() > 5 && checks_states[5]) target->rotation()  = pastedAttributes.rotation;
                            if (checks_states.size() > 6 && checks_states[6]) target->setSpeed(pastedAttributes.speed);
                            if (checks_states.size() > 7 && checks_states[7]) target->speedRamp() = pastedAttributes.speedRamp;
                            if (checks_states.size() > 8 && checks_states[8]) target->setTimeInterpolation(pastedAttributes.timeInterpolation);
                        }
                        pasteEffectsInto(target, pastedAttributes, effectStates);
                        pasteMasksInto(target, pastedAttributes, pasteOpacityMasks);
                        pasteAudioFxInto(target, pastedAttributes, audioFxStates);
                    }
                    onScrollChanged();
                    emit contentChanged();
                    // Clip audio effects are baked into the playback buffers.
                    if (pastesAudioFx) emit trackAudioFxChanged();
                },
                [this, snapshots, isAudio, isVideo, pastesAudioFx]() {
                    if (m_destroying.load(std::memory_order_acquire)) return;
                    // Undo: restore old values
                    if (!m_timeline) return;
                    for (const auto& snap : snapshots) {
                        Track* st = m_timeline->track(snap.trackIdx);
                        if (!st) continue;
                        size_t si = st->findClipIndexById(snap.clipId);
                        if (si >= st->clipCount()) continue;
                        Clip* target = st->clip(si);
                        if (isAudio && !isVideo) {
                            if (auto* ac = dynamic_cast<AudioClip*>(target)) {
                                ac->volume() = snap.oldVolume;
                                ac->pan() = snap.oldPan;
                            }
                            target->setSpeed(snap.oldSpeed);
                        } else {
                            target->opacity().setDefaultValue(snap.oldOpacity);
                            target->positionX().setDefaultValue(snap.oldPosX);
                            target->positionY().setDefaultValue(snap.oldPosY);
                            target->scaleX().setDefaultValue(snap.oldScaleX);
                            target->scaleY().setDefaultValue(snap.oldScaleY);
                            target->rotation().setDefaultValue(snap.oldRotation);
                            target->setSpeed(snap.oldSpeed);
                            target->speedRamp() = snap.oldSpeedRamp;
                            target->setTimeInterpolation(snap.oldTimeInterpolation);
                        }
                        auto& fx = target->effects();
                        for (size_t ei = fx.effectCount(); ei-- > 0;) {
                            const uint64_t id = fx.effect(ei).id();
                            if (std::find(snap.oldEffectIds.begin(), snap.oldEffectIds.end(), id)
                                == snap.oldEffectIds.end())
                                (void)fx.removeEffect(ei);
                        }
                        auto& masks = target->masks();
                        masks.erase(std::remove_if(masks.begin(), masks.end(),
                            [&snap](const OpacityMask& m) {
                                return std::find(snap.oldMaskIds.begin(),
                                                 snap.oldMaskIds.end(), m.maskId)
                                    == snap.oldMaskIds.end();
                            }), masks.end());
                        if (auto* audio = dynamic_cast<AudioClip*>(target);
                            audio && snap.oldAudioFx)
                            audio->audioFx() = snap.oldAudioFx->clone();
                    }
                    onScrollChanged();
                    emit contentChanged();
                    if (pastesAudioFx) emit trackAudioFxChanged();
                }));
        }
        pasteEdit.commit();
    }
}

// ═════════════════════════════════════════════════════════════════════════════
//  Copy attributes from the first selected clip
// ═════════════════════════════════════════════════════════════════════════════

void TimelinePanel::copyAttributesFromSelection()
{
    if (!m_timeline) return;

    // Use the first selected clip
    auto sel = m_selection.clips();
    if (sel.empty()) return;

    Track* track = m_timeline->track(sel[0].trackIndex);
    if (!track) return;
    size_t idx = track->findClipIndexById(sel[0].clipId);
    if (idx >= track->clipCount()) return;
    Clip* clip = track->clip(idx);
    if (!clip) return;

    AttributesClipboard ac;
    ac.opacity   = clip->opacity();
    ac.posX      = clip->positionX();
    ac.posY      = clip->positionY();
    ac.scaleX    = clip->scaleX();
    ac.scaleY    = clip->scaleY();
    ac.rotation  = clip->rotation();
    if (auto* audio = dynamic_cast<AudioClip*>(clip)) {
        ac.audioVolume = audio->volume();
        ac.audioPan = audio->pan();
    }
    ac.speed     = clip->speed();
    ac.speedRamp = clip->speedRamp();
    ac.timeInterpolation = clip->timeInterpolation();
    if (!clip->effects().isEmpty())
        ac.effects = std::shared_ptr<const EffectStack>(clip->effects().clone());
    for (const auto& mask : clip->masks())
        if (!mask.unassigned) ac.opacityMasks.push_back(mask);
    if (auto* audio = dynamic_cast<AudioClip*>(clip); audio && !audio->audioFx().empty())
        ac.audioFx = std::make_shared<const audiofx::FxChain>(audio->audioFx().clone());
    m_attrClipboard = std::move(ac);
}


} // namespace rt
