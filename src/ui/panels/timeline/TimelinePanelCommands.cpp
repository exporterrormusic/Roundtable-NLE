/*
 * TimelinePanelCommands.cpp — Editing setup, command execution, tool management.
 * Split from TimelinePanel.cpp for maintainability.
 *
 * Contains: setCommandStack(), setShortcutManager(), setActiveTool(),
 *           setSnappingEnabled(), setCaptionTrackVisible(), executeCommand().
 */

#include "panels/timeline/TimelinePanel.h"
#include "widgets/TimelineTrackWidget.h"

#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/EditOperations.h"
#include "command/CommandStack.h"
#include "command/Command.h"
#include "command/CompoundCommand.h"
#include "ShortcutManager.h"

#include <QApplication>
#include "ToolCursors.h"
#include <QKeyEvent>
#include <QCursor>

#include <spdlog/spdlog.h>

namespace rt {

void TimelinePanel::setCommandStack(CommandStack* stack)
{
    m_commandStack = stack;
}

void TimelinePanel::setShortcutManager(ShortcutManager* shortcuts)
{
    m_shortcuts = shortcuts;
    if (m_shortcuts)
        wireShortcuts();
}

void TimelinePanel::setActiveTool(EditTool tool)
{
    m_activeTool = tool;
    clearToolHover();
    updateCursorForTool(QApplication::keyboardModifiers());
    emit toolChanged(tool);
}

void TimelinePanel::setSnappingEnabled(bool enabled)
{
    if (m_snapEngine.isEnabled() == enabled) return;
    m_snapEngine.setEnabled(enabled);
    emit snappingChanged(enabled);
}

void TimelinePanel::setCaptionTrackVisible(bool visible)
{
    if (!m_timeline) return;
    // "Hidden" == caption track muted: the compositor skips muted video
    // tracks (so the burned-in overlay disappears), the state persists with
    // the project, and applyCaptionTrackVisibility() collapses the row.
    for (size_t i = 0; i < m_timeline->trackCount(); ++i) {
        Track* trk = m_timeline->track(i);
        if (trk && trk->isCaptionTrack()) {
            trk->setMuted(!visible);
            break;
        }
    }
    applyCaptionTrackVisibility();
    update();
}

void TimelinePanel::applyCaptionTrackVisibility()
{
    if (!m_timeline) return;
    // Hide BOTH the header and the content widget for the caption track so the
    // two parallel QVBoxLayouts stay aligned (hiding only one desyncs them and
    // shoves the rest of the timeline out of place).
    for (size_t i = 0; i < m_timeline->trackCount(); ++i) {
        Track* trk = m_timeline->track(i);
        if (!trk || !trk->isCaptionTrack()) continue;
        const bool show = !trk->isMuted();
        if (i < m_trackWidgets.size() && m_trackWidgets[i])
            m_trackWidgets[i]->setVisible(show);
        if (i < m_trackHeaders.size() && m_trackHeaders[i])
            m_trackHeaders[i]->setVisible(show);
        break;
    }
}

void TimelinePanel::executeCommand(std::unique_ptr<Command> cmd)
{
    if (cmd && m_commandStack) {
        // Recorded from before/after copies (EditSession.h); inside a drag's
        // gesture it simply joins that one undo step.
        executeTimelineEdit(m_commandStack, m_timeline, std::move(cmd));
        // Refresh all track widgets to reflect the change immediately
        onScrollChanged();
        // Notify workspace so ProgramMonitor re-composites
        emit contentChanged();
    }
}

EditSession* TimelinePanel::editSession() const noexcept
{
    return m_commandStack ? m_commandStack->editSession() : nullptr;
}

void TimelinePanel::ensureDragEditGesture()
{
    if (m_dragEdit.active() || !m_timeline) return;
    const char* description = nullptr;
    switch (m_dragMode) {
    case DragMode::ClipMove:         description = "Move clips"; break;
    case DragMode::ClipTrimHead:     description = "Trim clip head"; break;
    case DragMode::ClipTrimTail:     description = "Trim clip tail"; break;
    case DragMode::SlipTool:         description = "Slip clip"; break;
    case DragMode::SlideTool:        description = "Slide clip"; break;
    case DragMode::RollingEdit:      description = "Rolling edit"; break;
    case DragMode::TransitionTrim:   description = "Trim transition"; break;
    case DragMode::TransitionHandle: description = "Add Transition"; break;
    default:                         break;   // these modes change nothing
    }
    EditSession* edits = editSession();
    if (!description || !edits) return;
    m_dragEdit = EditGesture(*edits, description, *m_timeline);
}

void TimelinePanel::commitDragEditGesture()
{
    m_dragEdit.commit();
}

void TimelinePanel::cancelDragEditGesture()
{
    m_dragEdit.cancel();
}

void TimelinePanel::recordAppliedDragResult(std::unique_ptr<Command> cmd)
{
    if (!cmd || !m_commandStack) return;
    if (m_dragEdit.active()) {
        // The drag's gesture records the change; it keeps the bundle (and
        // any clips it removed, e.g. overwritten by the move) alive.
        if (EditSession* edits = editSession()) edits->absorb(std::move(cmd));
        return;
    }
    m_commandStack->pushWithoutExecute(std::move(cmd));
}

bool TimelinePanel::copySelectedTransitionToClipboard()
{
    if (!m_timeline || m_selectedTransitionTrack == SIZE_MAX
        || m_selectedTransitionIndex == SIZE_MAX)
        return false;

    EditOperations::copyTransition(*m_timeline, m_selectedTransitionTrack,
                                   m_selectedTransitionIndex, m_clipboard);
    return m_clipboard.hasStandaloneTransition();
}

std::unique_ptr<Command> TimelinePanel::makePasteCommand(int64_t playhead)
{
    if (!m_timeline) return nullptr;
    if (m_clipboard.hasStandaloneTransition()) {
        if (!m_lastClickedEdge.valid) return nullptr;
        auto command = EditOperations::pasteTransitionAtEdge(
            *m_timeline, m_clipboard, m_lastClickedEdge.clipRef.trackIndex,
            m_lastClickedEdge.clipRef.clipId, m_lastClickedEdge.edge);
        if (command)
            clearEditPointSelection();
        return command;
    }
    return EditOperations::paste(*m_timeline, m_clipboard, playhead);
}

void TimelinePanel::duplicateSelectedClips()
{
    if (!m_timeline || !m_commandStack) return;
    if (!executeTimelineEditBuiltLive(m_commandStack, m_timeline, "Duplicate Clips",
            [&] { return EditOperations::duplicateSelection(*m_timeline, m_selection); })) return;
    refreshTrackContents();
    setPlayheadPosition(m_timeline->playheadPosition());
    emit contentChanged();
}

// ═════════════════════════════════════════════════════════════════════════════
//  Cursor and shortcut wiring
// ═════════════════════════════════════════════════════════════════════════════

void TimelinePanel::updateCursorModifiers(const QKeyEvent& event)
{
    // A held modifier can change the next click without a mouse move.
    Qt::KeyboardModifier flag;
    switch (event.key()) {
    case Qt::Key_Alt: flag = Qt::AltModifier; break;
    case Qt::Key_Shift: flag = Qt::ShiftModifier; break;
    case Qt::Key_Control: flag = Qt::ControlModifier; break;
    default: return;
    }
    if (event.isAutoRepeat()) return;
    auto mods = event.modifiers();
    mods.setFlag(flag, event.type() == QEvent::KeyPress);
    updateCursorForTool(mods);
}

void TimelinePanel::updateCursorForTool(Qt::KeyboardModifiers mods)
{
    using enum ToolCursors::Kind;
    auto art = [this](ToolCursors::Kind kind) {
        return ToolCursors::get(kind, devicePixelRatioF());
    };

    auto resolve = [&]() -> QCursor {
        // Keep the chosen edge while dragging past the original cut.
        switch (m_dragMode) {
        case DragMode::ClipTrimHead: return art(m_activeTool == EditTool::Ripple ? RippleIn : TrimIn);
        case DragMode::ClipTrimTail: return art(m_activeTool == EditTool::Ripple ? RippleOut : TrimOut);
        case DragMode::ClipMove:
            return mods & Qt::AltModifier ? art(Copy) : QCursor(Qt::ArrowCursor);
        case DragMode::TransitionTrim: case DragMode::TransitionHandle:
        case DragMode::PendingClipClick: return cursor();
        default: break;
        }

        switch (m_activeTool) {
        case EditTool::Selection:
            if (m_timeline && m_toolHoverPos && m_dragMode == DragMode::None)
                return selectionCursor(*m_toolHoverPos, mods);
            return Qt::ArrowCursor;
        case EditTool::Razor:
            updateRazorHover();
            return art(Razor);
        case EditTool::Rolling: return art(Roll);
        case EditTool::Ripple:
            if (m_timeline && m_toolHoverPos) {
                if (auto ref = hitTestClip(*m_toolHoverPos)) {
                    const auto* track = m_timeline->track(ref->trackIndex);
                    const size_t index = track->findClipIndexById(ref->clipId);
                    if (index < track->clipCount() &&
                        rippleTail(*track->clip(index), m_toolHoverPos->x() - headerWidth()))
                        return art(RippleOut);
                }
            }
            return art(RippleIn);
        case EditTool::Slip: return art(Slip);
        case EditTool::Slide: return art(Slide);
        case EditTool::Text: return Qt::IBeamCursor;
        case EditTool::Zoom: return art(mods & Qt::AltModifier ? ZoomOut : ZoomIn);
        case EditTool::PenMask: return art(Pen);
        case EditTool::EllipseMask: return art(Ellipse);
        case EditTool::RectangleMask: return art(Rectangle);
        case EditTool::Eyedropper: return art(Eyedropper);
        }
        return Qt::ArrowCursor;
    };

    // Never push or pop app-wide wait, scrub or monitor cursors here.
    const QCursor next = resolve();
    if (cursor() != next || !testAttribute(Qt::WA_SetCursor))
        setCursor(next);
}

void TimelinePanel::wireShortcuts()
{
    if (!m_shortcuts) return;

    // ── Copy: copy selected clips to clipboard + copy attributes ──────
    m_shortcuts->setActionCallback(ShortcutManager::kCopy, [this]() {
        if (!m_timeline) return;
        if (!copySelectedTransitionToClipboard()) {
            EditOperations::copySelection(*m_timeline, m_selection, m_clipboard);
            copyAttributesFromSelection();
        }
    });

    // ── Cut: copy + delete selection ──────────────────────────────────
    m_shortcuts->setActionCallback(ShortcutManager::kCut, [this]() {
        if (!m_timeline || !m_commandStack) return;
        auto cmd = EditOperations::cutSelection(*m_timeline, m_selection, m_clipboard);
        if (cmd) {
            m_selection.clear();
            m_commandStack->execute(std::move(cmd));
            refreshTrackContents();
            emit selectionChanged();
            emit contentChanged();
        }
    });

    // ── Paste: overwrite at playhead ──────────────────────────────────
    m_shortcuts->setActionCallback(ShortcutManager::kPaste, [this]() {
        if (!m_timeline || !m_commandStack || m_clipboard.empty()) return;
        if (executeTimelineEditBuiltLive(m_commandStack, m_timeline, "Paste",
                [&] { return makePasteCommand(m_playheadTick); })) {
            refreshTrackContents();
            // Sync playhead from the model (the command moves it to end
            // of pasted content as part of its undoable state).
            setPlayheadPosition(m_timeline->playheadPosition());
            emit contentChanged();
        }
    });

    // ── Paste Insert: push clips right, insert at playhead ────────────
    m_shortcuts->setActionCallback(ShortcutManager::kPasteInsert, [this]() {
        if (!m_timeline || !m_commandStack || m_clipboard.empty()) return;
        if (executeTimelineEditBuiltLive(m_commandStack, m_timeline, "Paste Insert",
                [&] { return EditOperations::pasteInsert(*m_timeline, m_clipboard, m_playheadTick); })) {
            refreshTrackContents();
            // Sync playhead from the model (the command moves it to end
            // of inserted content as part of its undoable state).
            setPlayheadPosition(m_timeline->playheadPosition());
            emit contentChanged();
        }
    });

    // ── Paste Attributes: open dialog to choose which attributes ──────
    m_shortcuts->setActionCallback(ShortcutManager::kPasteAttributes, [this]() {
        showPasteAttributesDialog();
    });

    // ── Delete (Lift): remove selected clips ──────────────────────────
    m_shortcuts->setActionCallback(ShortcutManager::kDelete, [this]() {
        if (!m_timeline || !m_commandStack) return;
        auto cmd = EditOperations::deleteSelection(*m_timeline, m_selection);
        if (cmd) {
            m_selection.clear();
            m_commandStack->execute(std::move(cmd));
            refreshTrackContents();
            emit selectionChanged();
            emit contentChanged();
        }
    });

    // ── Ripple Delete: remove clips and close gaps ────────────────────
    m_shortcuts->setActionCallback(ShortcutManager::kRippleDel, [this]() {
        if (!m_timeline || !m_commandStack) return;
        auto cmd = EditOperations::rippleDelete(*m_timeline, m_selection);
        if (cmd) {
            m_selection.clear();
            m_commandStack->execute(std::move(cmd));
            refreshTrackContents();
            emit selectionChanged();
            emit contentChanged();
        }
    });

    // ── Duplicate: paste in-place offset ──────────────────────────────
    m_shortcuts->setActionCallback(ShortcutManager::kDuplicate, [this]() { duplicateSelectedClips(); });

    // ── Select All ────────────────────────────────────────────────────
    m_shortcuts->setActionCallback(ShortcutManager::kSelectAll, [this]() {
        if (!m_timeline) return;
        m_selection.selectAll(*m_timeline);
        refreshTrackContents();
        emit selectionChanged();
    });

    // ── Split Selected Clips (F) ────────────────────────────────────
    m_shortcuts->setActionCallback(ShortcutManager::kSplitAt, [this]() {
        if (!m_timeline || !m_commandStack || m_selection.empty()) return;
        // Build a compound command that splits each selected clip
        auto compound = std::make_unique<CompoundCommand>("Split Selected Clips");
        for (const auto& ref : m_selection.clips()) {
            if (ref.trackIndex < m_timeline->trackCount()) {
                auto cmd = EditOperations::splitClip(
                    *m_timeline, ref.trackIndex, ref.clipId, m_playheadTick);
                if (cmd)
                    compound->addCommand(std::move(cmd));
            }
        }
        if (compound->size() > 0) {
            m_commandStack->execute(std::move(compound));
            refreshTrackContents();
            emit contentChanged();
        }
    });

    // ── Split All Tracks (Shift+F) ───────────────────────────────────
    m_shortcuts->setActionCallback(ShortcutManager::kSplitAll, [this]() {
        if (!m_timeline || !m_commandStack) return;
        auto cmd = EditOperations::splitAllAtPlayhead(*m_timeline, m_playheadTick);
        if (cmd) {
            m_commandStack->execute(std::move(cmd));
            refreshTrackContents();
            emit contentChanged();
        }
    });

    // ── Tool shortcuts (A/B/R/N/S/U) ─────────────────────────────────
    m_shortcuts->setActionCallback(ShortcutManager::kToolSelection, [this]() {
        setActiveTool(EditTool::Selection);
    });
    m_shortcuts->setActionCallback(ShortcutManager::kToolRazor, [this]() {
        setActiveTool(EditTool::Razor);
    });
    m_shortcuts->setActionCallback(ShortcutManager::kToolRolling, [this]() {
        setActiveTool(EditTool::Rolling);
    });
    m_shortcuts->setActionCallback(ShortcutManager::kToolRipple, [this]() {
        setActiveTool(EditTool::Ripple);
    });
    m_shortcuts->setActionCallback(ShortcutManager::kToolSlip, [this]() {
        setActiveTool(EditTool::Slip);
    });
    m_shortcuts->setActionCallback(ShortcutManager::kToolSlide, [this]() {
        setActiveTool(EditTool::Slide);
    });
}

} // namespace rt
