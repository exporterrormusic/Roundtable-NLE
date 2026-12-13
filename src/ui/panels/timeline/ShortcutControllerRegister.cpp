/*
 * TimelineWorkspacePanelsShortcuts.cpp — Keyboard shortcut registration
 * extracted from TimelineWorkspacePanels.cpp::buildPanels().
 */

#include "panels/timeline/ShortcutController.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "ShortcutManager.h"

#include "command/CommandStack.h"
#include "edit/EditSession.h"
#include "command/commands/TransitionCmds.h"
#include "MainWindow.h"
#include "playback/PlaybackController.h"
#include "panels/effects/GraphicsEditorPanel.h"
#include "panels/effects/EffectControlsPanel.h"
#include "panels/monitors/ProgramMonitor.h"
#include "panels/monitors/SourceMonitor.h"
#include "panels/project/ProjectBin.h"
#include "panels/timeline/TimelinePanel.h"
#include "timeline/EditOperations.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "widgets/KeyboardFocusUtils.h"

#include <QApplication>
#include <QKeySequence>
#include <QShortcut>
#include <QWidget>

#include <functional>

namespace rt {

void ShortcutController::registerKeyboardShortcuts()
{
    m_ws->setFocusPolicy(Qt::StrongFocus);
    for (auto* btn : m_ws->toolButtons())
        if (btn) btn->setFocusPolicy(Qt::NoFocus);

    auto addShortcut = [this](const QKeySequence& key, auto&& fn) {
        auto* sc = new QShortcut(key, m_ws);
        sc->setContext(Qt::WidgetWithChildrenShortcut);
        connect(sc, &QShortcut::activated, this, std::forward<decltype(fn)>(fn));
    };
    auto addActionShortcut = [this](const char* actionId,
                                    const QKeySequence& fallback,
                                    auto&& fn) {
        auto* manager = m_ws->shortcutManager();
        std::function<void()> callback = std::forward<decltype(fn)>(fn);
        const auto* action = manager
            ? manager->action(QString::fromLatin1(actionId)) : nullptr;
        auto* sc = new QShortcut(action ? action->currentKey : fallback, m_ws);
        sc->setContext(Qt::WidgetWithChildrenShortcut);
        connect(sc, &QShortcut::activated, this, callback);
        if (manager) {
            // Menus and customized shortcuts must invoke this same
            // focus-sensitive target selection, not TimelinePanel's
            // older clip-only callback.
            manager->setActionCallback(QString::fromLatin1(actionId), callback);
            connect(manager, &ShortcutManager::shortcutChanged, sc,
                    [sc, id = QString::fromLatin1(actionId)](
                        const QString& changedId, const QKeySequence& changedKey) {
                if (changedId == id) sc->setKey(changedKey);
            });
        }
    };

    // Home / End follow the active transport target, just like Space / JKL.
    // The target is sticky (explicitly selected by clicking a monitor), so it
    // must not depend on the app's focus-follows-hover behavior.
    auto activeTransportController = [this]() -> PlaybackController* {
        if (m_ws->sourceTransportActive() && m_ws->sourceMonitor()
            && m_ws->sourceMonitor()->controller() && m_ws->sourceMonitor()->hasClip())
            return m_ws->sourceMonitor()->controller();
        return m_ws->playbackController();
    };
    addActionShortcut(ShortcutManager::kGoStart, Qt::Key_Home, [activeTransportController]() {
        if (keyboardFocusConsumesTextKeys()) return;
        if (auto* ctl = activeTransportController()) ctl->goToStart();
    });
    addActionShortcut(ShortcutManager::kGoEnd, Qt::Key_End, [activeTransportController]() {
        if (keyboardFocusConsumesTextKeys()) return;
        if (auto* ctl = activeTransportController()) ctl->goToEnd();
    });

    // Arrow keys — window-level so they work regardless of which panel has
    // focus (text inputs are still guarded).  Left/Right step frame-by-frame
    // with auto-repeat; Up/Down jump between edit points.
    auto addGlobalShortcut = [this](const char* actionId, const QKeySequence& fallback, auto&& fn) {
        auto* manager = m_ws->shortcutManager();
        std::function<void()> callback = std::forward<decltype(fn)>(fn);
        const auto* action = manager ? manager->action(QString::fromLatin1(actionId)) : nullptr;
        auto* sc = new QShortcut(action ? action->currentKey : fallback, m_ws);
        sc->setContext(Qt::WindowShortcut);
        connect(sc, &QShortcut::activated, this, callback);
        if (manager) {
            manager->setActionCallback(QString::fromLatin1(actionId), callback);
            connect(manager, &ShortcutManager::shortcutChanged, sc,
                    [sc, id = QString::fromLatin1(actionId)](const QString& changedId, const QKeySequence& changedKey) {
                if (changedId == id) sc->setKey(changedKey);
            });
        }
    };
    // Arrow keys nudge the playhead.  If playback is active, stop it first
    // (Premiere Pro behaviour: pressing Left/Right/Up/Down to navigate halts
    // playback rather than letting it run away from where the user is
    // looking).
    // Mirror keyPressEvent's routing: when the Source Monitor owns focus,
    // arrow keys drive its controller; otherwise the timeline controller.
    // Without this, Left/Right in the Source Monitor did nothing because
    // the global shortcut always poked the timeline playhead.
    // NOTE: isAncestorOf(self) returns false in Qt, so the focus check
    // must also handle the case where focus is on the SourceMonitor widget
    // itself (its eventFilter does setFocus() on the monitor on click).
    auto activeArrowController = [this]() -> PlaybackController* {
        QWidget* fw = QApplication::focusWidget();
        if (m_ws->sourceMonitor() && m_ws->sourceMonitor()->controller() &&
            m_ws->sourceMonitor()->hasClip() && fw &&
            (fw == m_ws->sourceMonitor() || m_ws->sourceMonitor()->isAncestorOf(fw)))
            return m_ws->sourceMonitor()->controller();
        return m_ws->playbackController();
    };
    auto stopPlaybackIfRunning = [activeArrowController]() {
        if (auto* ctl = activeArrowController(); ctl && ctl->isPlaying())
            ctl->pause();
    };
    addGlobalShortcut(ShortcutManager::kFrameBack, Qt::Key_Left, [activeArrowController, stopPlaybackIfRunning]() {
        if (keyboardFocusConsumesTextKeys()) return;
        stopPlaybackIfRunning();
        if (auto* ctl = activeArrowController()) ctl->stepBackward();
    });
    addGlobalShortcut(ShortcutManager::kFrameForward, Qt::Key_Right, [activeArrowController, stopPlaybackIfRunning]() {
        if (keyboardFocusConsumesTextKeys()) return;
        stopPlaybackIfRunning();
        if (auto* ctl = activeArrowController()) ctl->stepForward();
    });
    addGlobalShortcut(ShortcutManager::kPrevEdit, Qt::Key_Up, [activeArrowController, stopPlaybackIfRunning]() {
        if (keyboardFocusConsumesTextKeys()) return;
        stopPlaybackIfRunning();
        if (auto* ctl = activeArrowController()) ctl->goToPrevEditPoint();
    });
    addGlobalShortcut(ShortcutManager::kNextEdit, Qt::Key_Down, [activeArrowController, stopPlaybackIfRunning]() {
        if (keyboardFocusConsumesTextKeys()) return;
        stopPlaybackIfRunning();
        if (auto* ctl = activeArrowController()) ctl->goToNextEditPoint();
    });
    // Go to Gap is a sequence command, so it always drives the timeline.
    addGlobalShortcut(ShortcutManager::kPrevGap, QKeySequence(), [this]() {
        if (keyboardFocusConsumesTextKeys()) return;
        auto* ctl = m_ws->playbackController();
        if (!ctl) return;
        if (ctl->isPlaying()) ctl->pause();
        ctl->goToPrevGap();
    });
    addGlobalShortcut(ShortcutManager::kNextGap, QKeySequence(), [this]() {
        if (keyboardFocusConsumesTextKeys()) return;
        auto* ctl = m_ws->playbackController();
        if (!ctl) return;
        if (ctl->isPlaying()) ctl->pause();
        ctl->goToNextGap();
    });

    // Shift+I / Shift+O: go to in/out point
    addActionShortcut(ShortcutManager::kGoIn, Qt::SHIFT | Qt::Key_I, [this]() {
        if (m_ws->playbackController()) m_ws->playbackController()->goToInPoint();
    });
    addActionShortcut(ShortcutManager::kGoOut, Qt::SHIFT | Qt::Key_O, [this]() {
        if (m_ws->playbackController()) m_ws->playbackController()->goToOutPoint();
    });
    // Alt+X: clear in/out
    addActionShortcut(ShortcutManager::kClearIO, Qt::ALT | Qt::Key_X, [this]() {
        if (m_ws->timeline()) {
            EditOperations::clearInOutPoints(*m_ws->timeline());
            if (m_ws->timelinePanel()) m_ws->timelinePanel()->updateInOutRange();
            m_ws->syncProgramMonitorInOut();
        }
    });
    // Ctrl+Shift+X: clear in/out points
    addActionShortcut(ShortcutManager::kClearIOAlt, Qt::CTRL | Qt::SHIFT | Qt::Key_X, [this]() {
        if (m_ws->timeline()) {
            EditOperations::clearInOutPoints(*m_ws->timeline());
            if (m_ws->timelinePanel()) m_ws->timelinePanel()->updateInOutRange();
            m_ws->syncProgramMonitorInOut();
        }
    });
    // Ctrl+Shift+V: Paste Attributes dialog
    addActionShortcut(ShortcutManager::kPasteAttributes,
                      Qt::CTRL | Qt::SHIFT | Qt::Key_V, [this]() {
        if (m_ws->timelinePanel()) m_ws->timelinePanel()->showPasteAttributesDialog();
    });
    // Ctrl+Shift+C: Paste Insert
    addActionShortcut(ShortcutManager::kPasteInsert,
                      Qt::CTRL | Qt::SHIFT | Qt::Key_C, [this]() {
        if (m_ws->timeline() && m_ws->timelinePanel() && m_ws->commandStack() && !m_ws->timelinePanel()->clipboard().empty()) {
            const int64_t pasteTick = m_ws->playbackController() ? m_ws->playbackController()->currentTick() : 0;
            // pasteInsert applies while building: the gesture must open first.
            if (executeTimelineEditBuiltLive(m_ws->commandStack(), m_ws->timeline(),
                    "Paste Insert", [&] {
                        return EditOperations::pasteInsert(
                            *m_ws->timeline(), m_ws->timelinePanel()->clipboard(), pasteTick);
                    })) {
                if (m_ws->timelinePanel()) m_ws->timelinePanel()->refreshTrackContents();
                // Sync playhead from the model (the command moves it to end
                // of inserted content as part of its undoable state).
                int64_t modelTick = m_ws->timeline()->playheadPosition();
                m_ws->timelinePanel()->setPlayheadPosition(modelTick);
                if (m_ws->playbackController()) m_ws->playbackController()->seekTo(modelTick);
                m_ws->invalidateAudioSources();
                m_ws->invalidateCompositeCache();
                m_ws->updateTransformOverlay();
                if (m_ws->programMonitor()) m_ws->programMonitor()->requestRefresh();
                m_ws->schedulePostEditWork();
            }
        }
    });
    // Ctrl+V: paste at playhead (or paste keyframes if Effect Controls has
    //          keyframe clipboard, paste layer if Essential Graphics focused,
    //          or paste effect if one was copied from Effect Controls)
    addActionShortcut(ShortcutManager::kPaste, Qt::CTRL | Qt::Key_V, [this]() {
        auto* fw = QApplication::focusWidget();
        // ── Keyframe clipboard takes highest priority ──────────────────
        // If the user copied keyframes in Effect Controls, Ctrl+V pastes
        // them regardless of which panel currently has focus (matching
        // Premiere Pro behavior).
        if (m_ws->effectControlsPanel() && m_ws->effectControlsPanel()->hasKfClipboardData()
            && m_ws->effectControlsPanel()->clip()) {
            m_ws->effectControlsPanel()->pasteKeyframes();
            m_ws->invalidateCompositeCache();
            m_ws->updateTransformOverlay();
            if (m_ws->programMonitor()) m_ws->programMonitor()->requestRefresh();
            m_ws->schedulePostEditWork();
            return;
        }
        // Project Bin focused → paste the clipboard as an independent
        // duplicate (sequence, footage, or color matte).
        if (m_ws->projectBin() && m_ws->projectBin()->isAncestorOf(fw)) {
            m_ws->projectBin()->pasteClipboard();
            return;
        }
        bool egFocused = m_ws->graphicsEditorPanel() && m_ws->graphicsEditorPanel()->isAncestorOf(fw);
        bool pmFocused = m_ws->programMonitor() && m_ws->programMonitor()->isAncestorOf(fw);
        if (m_ws->graphicsEditorPanel() && (egFocused || (pmFocused && m_ws->selection().graphicLayerIdx >= 0))) {
            m_ws->graphicsEditorPanel()->pasteLayer();
            m_ws->invalidateCompositeCache();
            m_ws->scheduleOverlayRefresh();
            if (m_ws->programMonitor()) m_ws->programMonitor()->requestRefresh();
            return;
        }
        // Effect Controls has a copied mask → paste it onto the current
        // clip (selected effect, else Opacity). Like effects, no EC focus
        // needed; Ctrl+C on the timeline clears it.
        if (m_ws->effectControlsPanel() && m_ws->effectControlsPanel()->hasCopiedMask()
            && m_ws->effectControlsPanel()->clip()) {
            if (m_ws->effectControlsPanel()->pasteMask()) {
                m_ws->invalidateCompositeCache();
                m_ws->updateTransformOverlay();
                if (m_ws->programMonitor()) m_ws->programMonitor()->requestRefresh();
                m_ws->schedulePostEditWork();
            }
            return;
        }
        // Effect Controls has a copied effect → paste it onto the current
        // clip. Does NOT require EC focus — the user may have clicked a
        // different clip on the timeline after copying the effect.
        // (Ctrl+C on the timeline clears the effect clipboard, so this
        //  only fires when the last copy was an effect.)
        if (m_ws->effectControlsPanel() && m_ws->effectControlsPanel()->hasCopiedEffect()
            && m_ws->effectControlsPanel()->clip()) {
            m_ws->effectControlsPanel()->pasteEffect();
            m_ws->invalidateCompositeCache();
            m_ws->updateTransformOverlay();
            if (m_ws->programMonitor()) m_ws->programMonitor()->requestRefresh();
            m_ws->schedulePostEditWork();
            return;
        }
        if (m_ws->timeline() && m_ws->timelinePanel() && m_ws->commandStack() && !m_ws->timelinePanel()->clipboard().empty()) {
            const int64_t pasteTick = m_ws->playbackController() ? m_ws->playbackController()->currentTick() : 0;
            // paste applies while building (add + overwrite trims): the
            // gesture must open first or undo leaves overwritten clips cut.
            if (executeTimelineEditBuiltLive(m_ws->commandStack(), m_ws->timeline(),
                    "Paste", [&] {
                        return m_ws->timelinePanel()->makePasteCommand(pasteTick);
                    })) {
                if (m_ws->timelinePanel()) m_ws->timelinePanel()->refreshTrackContents();
                // Sync playhead from the model (the command moves it to end
                // of pasted content as part of its undoable state).
                int64_t modelTick = m_ws->timeline()->playheadPosition();
                m_ws->timelinePanel()->setPlayheadPosition(modelTick);
                if (m_ws->playbackController()) m_ws->playbackController()->seekTo(modelTick);
                m_ws->invalidateAudioSources();
                m_ws->invalidateCompositeCache();
                m_ws->updateTransformOverlay();
                if (m_ws->programMonitor()) m_ws->programMonitor()->requestRefresh();
                m_ws->schedulePostEditWork();
            }
        }
    });
    // Ctrl+X: cut (or cut keyframes if Effect Controls has selection)
    addActionShortcut(ShortcutManager::kCut, Qt::CTRL | Qt::Key_X, [this]() {
        // ── Keyframe selection in Effect Controls → cut keyframes ──────
        if (m_ws->effectControlsPanel() && m_ws->effectControlsPanel()->hasSelectedKeyframes()) {
            m_ws->effectControlsPanel()->cutSelectedKeyframes();
            return;
        }
        if (!m_ws->timeline() || !m_ws->timelinePanel() || !m_ws->commandStack()) return;
        auto& cb = m_ws->timelinePanel()->mutableClipboard();
        auto cmd = EditOperations::cutSelection(*m_ws->timeline(),
            m_ws->timelinePanel()->selection(), cb);
        if (cmd) {
            m_ws->timelinePanel()->selection().clear();
            executeTimelineEdit(m_ws->commandStack(), m_ws->timeline(), std::move(cmd));
            m_ws->timelinePanel()->refreshTrackContents();
            m_ws->invalidateAudioSources();
            m_ws->invalidateCompositeCache();
            m_ws->updateTransformOverlay();
            if (m_ws->programMonitor()) m_ws->programMonitor()->requestRefresh();
        }
    });
    // Ctrl+C: copy (or copy keyframes if Effect Controls has selection,
    //          or copy layer if Essential Graphics focused,
    //          or copy effect if Effect Controls focused)
    addActionShortcut(ShortcutManager::kCopy, Qt::CTRL | Qt::Key_C, [this]() {
        auto* fw = QApplication::focusWidget();
        // ── Keyframe selection in Effect Controls → copy keyframes ─────
        if (m_ws->effectControlsPanel() && m_ws->effectControlsPanel()->hasSelectedKeyframes()) {
            m_ws->effectControlsPanel()->copySelectedKeyframes();
            return;
        }
        // Project Bin focused → copy the current selection (sequence,
        // footage, or color matte) to the bin clipboard.
        if (m_ws->projectBin() && m_ws->projectBin()->isAncestorOf(fw)) {
            m_ws->projectBin()->copySelection();
            if (m_ws->effectControlsPanel()) {
                m_ws->effectControlsPanel()->clearCopiedEffect();
                m_ws->effectControlsPanel()->clearKfClipboard();
            }
            return;
        }
        bool egFocused = m_ws->graphicsEditorPanel() && m_ws->graphicsEditorPanel()->isAncestorOf(fw);
        bool pmFocused = m_ws->programMonitor() && m_ws->programMonitor()->isAncestorOf(fw);
        if (m_ws->graphicsEditorPanel() && (egFocused || (pmFocused && m_ws->selection().graphicLayerIdx >= 0))) {
            m_ws->graphicsEditorPanel()->copySelectedLayer();
            if (m_ws->effectControlsPanel()) {
                m_ws->effectControlsPanel()->clearCopiedEffect();
                m_ws->effectControlsPanel()->clearKfClipboard();
            }
            return;
        }
        // Effect Controls focused with a selected mask → copy the mask
        // (Premiere: select a mask, Ctrl+C, select Opacity on another clip,
        // Ctrl+V).
        if (m_ws->effectControlsPanel() && m_ws->effectControlsPanel()->isAncestorOf(fw)
            && m_ws->effectControlsPanel()->hasSelectedMask()
            && m_ws->effectControlsPanel()->copySelectedMask()) {
            return;
        }
        // Effect Controls focused with a selected effect → copy the effect
        if (m_ws->effectControlsPanel() && m_ws->effectControlsPanel()->isAncestorOf(fw)
            && m_ws->effectControlsPanel()->hasSelectedEffect()) {
            m_ws->effectControlsPanel()->copySelectedEffect();
            return;
        }
        if (!m_ws->timeline() || !m_ws->timelinePanel()) return;
        // Copying a clip on the timeline → clear any stale effect
        // and keyframe clipboards so Ctrl+V pastes the clip.
        if (m_ws->effectControlsPanel()) {
            m_ws->effectControlsPanel()->clearCopiedEffect();
            m_ws->effectControlsPanel()->clearKfClipboard();
        }
        if (!m_ws->timelinePanel()->copySelectedTransitionToClipboard()) {
            EditOperations::copySelection(*m_ws->timeline(),
                m_ws->timelinePanel()->selection(),
                m_ws->timelinePanel()->mutableClipboard());
            m_ws->timelinePanel()->copyAttributesFromSelection();
        }
    });
    addActionShortcut(ShortcutManager::kDuplicate, Qt::CTRL | Qt::Key_D, [this]() {
        if (keyboardFocusConsumesTextKeys()) return;
        auto* focus = QApplication::focusWidget();
        if (auto* bin = m_ws->projectBin(); bin && (focus == bin || bin->isAncestorOf(focus))) {
            bin->duplicateSelection();
            return;
        }
        if (auto* panel = m_ws->timelinePanel()) panel->duplicateSelectedClips();
    });
    // Shift+Delete: extract (ripple delete)
    auto rippleDelete = [this]() {
        if (!m_ws->timeline() || !m_ws->timelinePanel() || !m_ws->commandStack()) return;
        auto cmd = EditOperations::rippleDelete(*m_ws->timeline(),
            m_ws->timelinePanel()->selection());
        if (cmd) {
            m_ws->timelinePanel()->selection().clear();
            executeTimelineEdit(m_ws->commandStack(), m_ws->timeline(), std::move(cmd));
            m_ws->timelinePanel()->refreshTrackContents();
            m_ws->invalidateAudioSources();
            m_ws->invalidateCompositeCache();
            m_ws->updateTransformOverlay();
            if (m_ws->programMonitor()) m_ws->programMonitor()->requestRefresh();
            m_ws->schedulePostEditWork();
        }
    };
    addActionShortcut(ShortcutManager::kRippleDel,
                      Qt::SHIFT | Qt::Key_Delete, rippleDelete);
    // Ctrl+A: select all
    addActionShortcut(ShortcutManager::kSelectAll,
                      Qt::CTRL | Qt::Key_A, [this]() {
        if (m_ws->projectBin() && m_ws->projectBin()->isAncestorOf(
                QApplication::focusWidget())) {
            m_ws->projectBin()->selectAllItems();
            return;
        }
        if (!m_ws->timeline() || !m_ws->timelinePanel()) return;
        m_ws->timelinePanel()->selection().selectAll(*m_ws->timeline());
        emit m_ws->timelinePanel()->selectionChanged();
    });
    // Ctrl+Shift+A: deselect all
    addActionShortcut(ShortcutManager::kDeselectAll, Qt::CTRL | Qt::SHIFT | Qt::Key_A, [this]() {
        if (!m_ws->timelinePanel()) return;
        m_ws->timelinePanel()->selection().clear();
        emit m_ws->timelinePanel()->selectionChanged();
    });

    // Ctrl+B: New Bin when Project Bin is focused
    addActionShortcut(ShortcutManager::kNewBin, Qt::CTRL | Qt::Key_B, [this]() {
        if (m_ws->projectBin() && m_ws->projectBin()->isAncestorOf(
                QApplication::focusWidget())) {
            m_ws->projectBin()->createNewBin();
            return;
        }
    });

    // Ctrl+T: add default transition
    addActionShortcut(ShortcutManager::kDefaultTransition, Qt::CTRL | Qt::Key_T, [this]() {
        if (!m_ws->timeline() || !m_ws->commandStack() || !m_ws->timelinePanel()) return;
        auto edge = m_ws->timelinePanel()->lastClickedEdge();
        if (!edge.valid) return;

        Track* track = m_ws->timeline()->track(edge.clipRef.trackIndex);
        if (!track || track->isLocked()) return;

        size_t clipIdx = track->findClipIndexById(edge.clipRef.clipId);
        if (clipIdx >= track->clipCount()) return;

        const Clip* clip = track->clip(clipIdx);
        Transition trans = EditOperations::defaultTransitionAtEdge(
            *track, *clip, edge.edge, kDefaultTransitionDuration);

        // Preserve the requested edge and transition type, but shorten the
        // default duration when the opposite edge already uses some of this
        // clip. Only reject when there is no positive duration left.
        if (!EditOperations::fitTransitionToAvailableDuration(*track, trans))
            return;

        auto cmd = std::make_unique<AddTransitionCommand>(
            track, clipIdx, clipIdx, trans);
        executeTimelineEdit(m_ws->commandStack(), m_ws->timeline(), std::move(cmd));

        m_ws->invalidateCompositeCache();
        // A cross-dissolve on an audio track bakes its crossfade into the
        // mixed audio source; rebuild it now so the transition is audible
        // immediately instead of only after its duration is adjusted.
        m_ws->invalidateAudioSources();
        if (m_ws->timelinePanel()) {
            m_ws->timelinePanel()->rebuildTracks();
            // The edge click that primed this transition left an edit-point
            // bracket painted at the cut.  rebuildTracks() reuses widgets
            // in place and doesn't touch it, so clear it explicitly — the
            // transition is now applied and the bracket would otherwise
            // sit there looking like a stuck selection until the next click.
            m_ws->timelinePanel()->clearEditPointSelection();
        }
        if (m_ws->programMonitor()) m_ws->programMonitor()->requestRefresh();
    });

    // Ctrl+=: zoom in
    addActionShortcut(ShortcutManager::kZoomIn, Qt::CTRL | Qt::Key_Equal, [this]() {
        if (m_ws->timelinePanel()) {
            auto& engine = m_ws->timelinePanel()->layoutEngine();
            double anchorPx = engine.viewportWidth() * 0.5;
            if (m_ws->playbackController()) {
                double playheadPx = engine.timeToPixelX(m_ws->playbackController()->currentTick());
                if (playheadPx >= 0.0 && playheadPx <= engine.viewportWidth())
                    anchorPx = playheadPx;
            }
            engine.zoomAt(anchorPx, 1.3);
            m_ws->timelinePanel()->notifyZoomChanged();
        }
    });
    // Ctrl+-: zoom out
    addActionShortcut(ShortcutManager::kZoomOut, Qt::CTRL | Qt::Key_Minus, [this]() {
        if (m_ws->timelinePanel()) {
            auto& engine = m_ws->timelinePanel()->layoutEngine();
            double anchorPx = engine.viewportWidth() * 0.5;
            if (m_ws->playbackController()) {
                double playheadPx = engine.timeToPixelX(m_ws->playbackController()->currentTick());
                if (playheadPx >= 0.0 && playheadPx <= engine.viewportWidth())
                    anchorPx = playheadPx;
            }
            engine.zoomAt(anchorPx, 1.0 / 1.3);
            m_ws->timelinePanel()->notifyZoomChanged();
        }
    });

    // Ctrl+E: switch to Export tab
    addActionShortcut(ShortcutManager::kOpenExport, Qt::CTRL | Qt::Key_E, [this]() {
        for (QWidget* w = m_ws->parentWidget(); w; w = w->parentWidget()) {
            if (auto* mw = qobject_cast<MainWindow*>(w)) {
                mw->setCurrentPage(Page::Export);
                break;
            }
        }
    });

    // Give this widget focus so shortcuts work immediately
    m_ws->setFocus();
}

} // namespace rt
