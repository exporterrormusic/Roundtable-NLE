/*
 * TimelinePanelHitTest.cpp — Hit-testing and drag-reorder helpers.
 * Split from TimelinePanel.cpp for maintainability.
 *
 * Contains: hitTestClip(), hitTestTrack(), hitTestTransitionEdge(),
 *           computeReorderInsertionIndex(), updateReorderOverlay().
 */

#include "panels/timeline/TimelinePanel.h"
#include "panels/timeline/TimelinePanelInternal.h"
#include "widgets/TimelineTrackWidget.h"

#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/EditOperations.h"
#include "timeline/Transition.h"
#include "ToolCursors.h"

#include <QPoint>
#include <QGuiApplication>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <limits>

namespace rt {

// ═════════════════════════════════════════════════════════════════════════════
//  Hit testing
// ═════════════════════════════════════════════════════════════════════════════

std::optional<ClipRef> TimelinePanel::hitTestClip(const QPointF& pos) const
{
    if (!m_timeline) return std::nullopt;

    double px = pos.x() - headerWidth();
    int64_t tick = m_layoutEngine.pixelXToTime(px);
    size_t ti = hitTestTrack(pos.y());

    if (ti >= m_timeline->trackCount()) return std::nullopt;

    const Track* track = m_timeline->track(ti);
    for (size_t ci = 0; ci < track->clipCount(); ++ci)
    {
        const Clip* clip = track->clip(ci);
        if (tick >= clip->timelineIn() && tick < clip->timelineOut())
            return ClipRef{ti, clip->id()};
    }
    return std::nullopt;
}

size_t TimelinePanel::hitTestTrack(double y) const
{
    if (!m_timeline) return SIZE_MAX;

    // Use the actual widget positions of the track widgets.
    // The track widgets live inside m_trackContentArea which is inside
    // m_verticalScroll.  We map each widget's position to TimelinePanel
    // coordinates for accurate hit-testing that accounts for scroll offset.
    for (size_t i = 0; i < m_trackWidgets.size(); ++i)
    {
        auto tw = m_trackWidgets[i];
        QPoint topLeft = tw->mapTo(this, QPoint(0, 0));
        double trackTop    = topLeft.y();
        double trackBottom = trackTop + tw->height();
        if (y >= trackTop && y < trackBottom)
            return i;
    }
    return SIZE_MAX;
}

QRect TimelinePanel::trackRowRect(size_t trackIndex) const
{
    if (trackIndex >= m_trackWidgets.size()) return {};
    const auto tw = m_trackWidgets[trackIndex];
    return QRect(tw->mapTo(this, QPoint(0, 0)), tw->size());
}

std::optional<ClipRef> TimelinePanel::hitTestEdgeHalo(size_t ti, double px) const
{
    if (!m_timeline || ti >= m_timeline->trackCount()) return std::nullopt;
    const Track* track = m_timeline->track(ti);
    if (!track) return std::nullopt;

    std::optional<ClipRef> best;
    double bestDist = std::numeric_limits<double>::max();
    for (size_t ci = 0; ci < track->clipCount(); ++ci) {
        const Clip* c = track->clip(ci);
        if (!c) continue;
        const double l = m_layoutEngine.timeToPixelX(c->timelineIn());
        const double r = m_layoutEngine.timeToPixelX(c->timelineOut());
        const bool right = px >= r;          // outside, past the tail
        if (!right && px > l) continue;      // inside the clip: not a halo
        const double dist = right ? px - r : l - px;
        double zone = edgeGrabPx(r - l);
        // Neighbor gaps only shrink the grab zone. Skip distant edges
        // before looking for neighbors on every pointer move.
        if (dist >= zone || dist >= bestDist) continue;

        // Width of the empty space on that side, up to the next clip.
        double gapPx = std::numeric_limits<double>::max();
        for (size_t cj = 0; cj < track->clipCount(); ++cj) {
            const Clip* n = track->clip(cj);
            if (!n || cj == ci) continue;
            if (right) {
                const double nl = m_layoutEngine.timeToPixelX(n->timelineIn());
                if (nl >= r) gapPx = std::min(gapPx, nl - r);
            } else {
                const double nr = m_layoutEngine.timeToPixelX(n->timelineOut());
                if (nr <= l) gapPx = std::min(gapPx, l - nr);
            }
        }
        zone = std::min(zone, gapPx / 3.0);

        if (dist < zone && dist < bestDist) {
            bestDist = dist;
            best = ClipRef{ti, c->id()};
        }
    }
    return best;
}

std::optional<TimelinePanel::TransitionHandleHit>
TimelinePanel::hitTestTransitionHandle(const QPointF& pos) const
{
    if (!m_timeline || m_activeTool != EditTool::Selection) return std::nullopt;
    const size_t ti = hitTestTrack(pos.y());
    if (ti >= m_timeline->trackCount() || ti >= m_trackWidgets.size()
        || !m_trackWidgets[ti])
        return std::nullopt;
    const Track* track = m_timeline->track(ti);
    if (!track || track->isLocked() || track->isDivider()
        || track->isCaptionTrack())
        return std::nullopt;

    // Only the band along the clip's top grabs a handle; the rest of the
    // edge height still trims (Premiere's handles famously steal trims).
    const auto tw = m_trackWidgets[ti];
    const double pad = ClipLayoutRect::kTrackPadding;
    const double clipTop = tw->mapTo(this, QPoint(0, 0)).y() + pad;
    const double band =
        TimelineTrackWidget::transitionHandleBand(tw->height() - 2.0 * pad);
    if (band <= 0.0 || pos.y() < clipTop || pos.y() >= clipTop + band)
        return std::nullopt;

    const double px = pos.x() - headerWidth();
    for (size_t ci = 0; ci < track->clipCount(); ++ci) {
        const Clip* clip = track->clip(ci);
        if (!clip) continue;
        const double left = m_layoutEngine.timeToPixelX(clip->timelineIn());
        const double right = m_layoutEngine.timeToPixelX(clip->timelineOut());
        if (px < left || px >= right) continue;
        if (right - left < TimelineTrackWidget::kTransitionHandleMinClipPx)
            return std::nullopt;
        constexpr double zone = TimelineTrackWidget::kTransitionHandleZone;
        if (px - left < zone && !EditOperations::clipEdgeHasTransition(
                                    *track, clip->id(), ClipEdge::Head))
            return TransitionHandleHit{ti, clip->id(), ClipEdge::Head};
        if (right - px < zone && !EditOperations::clipEdgeHasTransition(
                                     *track, clip->id(), ClipEdge::Tail))
            return TransitionHandleHit{ti, clip->id(), ClipEdge::Tail};
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<TimelinePanel::TransitionEdgeHit>
TimelinePanel::hitTestTransitionEdge(size_t ti, double px, double tolerance) const
{
    if (!m_timeline || ti >= m_timeline->trackCount()) return std::nullopt;
    const auto* track = m_timeline->track(ti);
    if (!track || track->isLocked()) return std::nullopt;
    for (size_t i = 0; i < track->transitionCount(); ++i) {
        const auto* trans = track->transition(i);
        if (!trans) continue;
        int64_t start, end;
        trans->getRange(start, end);
        // A single-sided transition only exposes its inner edge.
        if ((trans->rightClipId == 0 || trans->leftClipId != 0)
            && std::abs(px - m_layoutEngine.timeToPixelX(start)) < tolerance)
            return TransitionEdgeHit{i, ClipEdge::Head};
        if ((trans->leftClipId == 0 || trans->rightClipId != 0)
            && std::abs(px - m_layoutEngine.timeToPixelX(end)) < tolerance)
            return TransitionEdgeHit{i, ClipEdge::Tail};
    }
    return std::nullopt;
}

bool TimelinePanel::rippleTail(const Clip& clip, double px) const
{
    const double left = m_layoutEngine.timeToPixelX(clip.timelineIn());
    const double right = m_layoutEngine.timeToPixelX(clip.timelineOut());
    return std::abs(px - right) < edgeGrabPx(right - left);
}

QCursor TimelinePanel::selectionCursor(const QPointF& pos, Qt::KeyboardModifiers mods)
{
    using Kind = ToolCursors::Kind;
    const size_t ti = hitTestTrack(pos.y());
    const double px = pos.x() - headerWidth();
    const auto* track = ti < m_timeline->trackCount() ? m_timeline->track(ti) : nullptr;
    int64_t edgeTick = -1;
    uint64_t handleClip = 0;
    int hotEdge = -1;
    auto transition = [&](ClipEdge edge) {
        return ToolCursors::get(edge == ClipEdge::Head ? Kind::TransitionIn : Kind::TransitionOut,
                                devicePixelRatioF());
    };

    // Match the press order, including the wider transition fallback
    // that only applies when the pointer is already in a clip-edge zone.
    auto resolve = [&]() -> QCursor {
        if (!track || track->isLocked()) return Qt::ArrowCursor;
        if (auto hit = hitTestTransitionEdge(ti, px, 8.0))
            return transition(hit->edge);
        const bool handles = canGrabTransitionHandle(mods) && !track->isCaptionTrack();
        if (handles) {
            if (auto handle = hitTestTransitionHandle(pos)) {
                handleClip = handle->clipId;
                hotEdge = handle->edge == ClipEdge::Head ? 0 : 1;
                return Qt::PointingHandCursor;
            }
        }
        if (mods & Qt::ShiftModifier) return Qt::ArrowCursor;

        auto ref = hitTestClip(pos);
        if (ref && handles) handleClip = ref->clipId;
        if (!ref) ref = hitTestEdgeHalo(ti, px);
        if (!ref) return Qt::ArrowCursor;
        const auto index = track->findClipIndexById(ref->clipId);
        if (index >= track->clipCount()) return Qt::ArrowCursor;
        const auto* clip = track->clip(index);
        const double left = m_layoutEngine.timeToPixelX(clip->timelineIn());
        const double right = m_layoutEngine.timeToPixelX(clip->timelineOut());
        const double zone = edgeGrabPx(right - left);
        const bool head = std::abs(px - left) < zone;
        if (!head && std::abs(px - right) >= zone) return Qt::ArrowCursor;
        if (auto hit = hitTestTransitionEdge(ti, px, 10.0))
            return transition(hit->edge);
        edgeTick = head ? clip->timelineIn() : clip->timelineOut();
        return ToolCursors::get(head ? Kind::TrimIn : Kind::TrimOut, devicePixelRatioF());
    };

    const QCursor next = resolve();
    for (const auto& tw : m_trackWidgets) {
        if (!tw) continue;
        const bool here = tw->trackIndex() == ti;
        tw->setTransitionHandleHover(here ? handleClip : 0, here ? hotEdge : -1);
        tw->setHoverEdgeTick(here ? edgeTick : -1);
    }
    return next;
}

void TimelinePanel::updateRazorHover()
{
    if (m_activeTool != EditTool::Razor || m_dragMode != DragMode::None) return;

    TimelineTrackWidget* next = nullptr;
    int64_t tick = -1;
    const auto* viewport = m_verticalScroll->viewport();
    if (m_timeline && m_toolHoverPos &&
        viewport->rect().contains(viewport->mapFrom(this, m_toolHoverPos->toPoint()))) {
        const auto ti = hitTestTrack(m_toolHoverPos->y());
        const auto* track = ti < m_timeline->trackCount() ? m_timeline->track(ti) : nullptr;
        if (track && !track->isLocked() && ti < m_trackWidgets.size()) {
            tick = m_layoutEngine.pixelXToTime(m_toolHoverPos->x() - headerWidth());
            // Usually still over the same clip. Recheck its current bounds
            // after every edit and never keep a Clip* across events.
            const auto canSplit = [tick](const Clip* clip) {
                return clip && tick > clip->timelineIn() && tick < clip->timelineOut();
            };
            if (!canSplit(track->clip(m_razorHoverClip))) {
                m_razorHoverClip = SIZE_MAX;
                for (size_t i = 0; i < track->clipCount(); ++i) {
                    const auto* clip = track->clip(i);
                    if (clip->timelineIn() >= tick) break;
                    if (canSplit(clip)) {
                        m_razorHoverClip = i;
                        break;
                    }
                }
            }
            if (m_razorHoverClip != SIZE_MAX) next = m_trackWidgets[ti];
        }
    }
    if (m_razorHoverTrack != next) {
        if (m_razorHoverTrack) m_razorHoverTrack->setRazorTick(-1);
        m_razorHoverTrack = next;
    }
    if (next) next->setRazorTick(tick);
}

void TimelinePanel::clearToolHover()
{
    if (m_razorHoverTrack) m_razorHoverTrack->setRazorTick(-1);
    m_razorHoverTrack.clear();
    m_razorHoverClip = SIZE_MAX;
    for (const auto& tw : m_trackWidgets) {
        if (!tw) continue;
        tw->setTransitionHandleHover(0, -1);
        tw->setHoverEdgeTick(-1);
    }
}

void TimelinePanel::leaveEvent(QEvent* event)
{
    m_toolHoverPos.reset();
    if (m_dragMode == DragMode::None) {
        clearToolHover();
        updateCursorForTool(QGuiApplication::keyboardModifiers());
    }
    QWidget::leaveEvent(event);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Drag-reorder helpers: phantom insertion line + insertion-index mapping
// ═════════════════════════════════════════════════════════════════════════════

size_t TimelinePanel::computeReorderInsertionIndex(const QPoint& globalMousePos) const
{
    // Map global Y to the track-header column in local coordinates, then find
    // which track-gap the cursor is closest to. Returns index in [0..count].
    if (m_trackHeaders.empty()) return 0;
    if (!m_trackHeaderArea) return 0;

    const QPoint localInArea = m_trackHeaderArea->mapFromGlobal(globalMousePos);
    const int y = localInArea.y();

    // Headers are laid out top-to-bottom inside m_trackHeaderArea with a
    // leading stretch. Find the closest gap (before/after each header).
    // Divider rows participate so their top and bottom edges remain distinct
    // drop slots. The model separately guards the permanent V/A boundary.
    int bestIdx = 0;
    int bestDist = std::numeric_limits<int>::max();
    for (size_t i = 0; i < m_trackHeaders.size(); ++i) {
        auto hdr = m_trackHeaders[i];
        if (!hdr) continue;
        int top    = hdr->y();
        int bottom = hdr->y() + hdr->height();
        int mid    = (top + bottom) / 2;
        // Candidate "above this track" (insertion index = i)
        int dTop = std::abs(y - top);
        if (dTop < bestDist) { bestDist = dTop; bestIdx = static_cast<int>(i); }
        // Candidate "below this track" (insertion index = i + 1)
        int dBot = std::abs(y - bottom);
        if (dBot < bestDist) { bestDist = dBot; bestIdx = static_cast<int>(i) + 1; }
        // If cursor is strictly inside the upper half, treat as "above"
        if (y >= top && y <= mid) {
            bestIdx = static_cast<int>(i);
            break;
        }
        if (y > mid && y <= bottom) {
            bestIdx = static_cast<int>(i) + 1;
            break;
        }
    }
    if (bestIdx < 0) bestIdx = 0;
    const int maxIdx = static_cast<int>(m_trackHeaders.size());
    if (bestIdx > maxIdx) bestIdx = maxIdx;
    return static_cast<size_t>(bestIdx);
}

void TimelinePanel::updateReorderOverlay(const QPoint& globalMousePos)
{
    if (!m_ghostOverlay) return;
    size_t insertIdx = computeReorderInsertionIndex(globalMousePos);

    // Compute Y of the insertion line in TimelinePanel coords, spanning the
    // full width of the panel so it's visible over both header and tracks.
    int lineY = 0;
    if (m_trackHeaders.empty() || !m_trackHeaderArea) {
        lineY = 0;
    } else if (insertIdx == 0) {
        auto first = m_trackHeaders.front();
        QPoint tl = first->mapTo(this, QPoint(0, 0));
        lineY = tl.y();
    } else if (insertIdx >= m_trackHeaders.size()) {
        auto last = m_trackHeaders.back();
        QPoint tl = last->mapTo(this, QPoint(0, last->height()));
        lineY = tl.y();
    } else {
        auto hdr = m_trackHeaders[insertIdx];
        QPoint tl = hdr->mapTo(this, QPoint(0, 0));
        lineY = tl.y();
    }

    constexpr int kBarH = 3;
    m_ghostOverlay->setGeometry(0, lineY - kBarH / 2, width(), kBarH);
    m_ghostOverlay->reorderMode = true;
    m_ghostOverlay->raise();
    m_ghostOverlay->show();
    m_ghostOverlay->update();
}

// ═════════════════════════════════════════════════════════════════════════════
//  Snap indicator
// ═════════════════════════════════════════════════════════════════════════════

void TimelinePanel::setSnapIndicator(int64_t tick)
{
    m_snapIndicatorTick = tick;
    for (auto& twPtr : m_trackWidgets)
        if (auto* tw = twPtr.data())
            tw->setSnapIndicatorTick(tick);
}

void TimelinePanel::setEditPointSelection(size_t trackIndex, int64_t tick,
                                          EditPointSide side)
{
    for (size_t i = 0; i < m_trackWidgets.size(); ++i) {
        auto* tw = m_trackWidgets[i].data();
        if (!tw) continue;
        if (i == trackIndex)
            tw->setEditPointTick(tick, side);
        else
            tw->setEditPointTick(-1);
    }
}

void TimelinePanel::clearEditPointSelection()
{
    m_lastClickedEdge.valid = false;
    for (auto& twPtr : m_trackWidgets)
        if (auto* tw = twPtr.data())
            tw->setEditPointTick(-1);
}

void TimelinePanel::notifyClipFocused(const ClipRef& ref)
{
    if (!m_timeline) return;
    Track* track = m_timeline->track(ref.trackIndex);
    if (!track) return;
    const size_t idx = track->findClipIndexById(ref.clipId);
    if (idx < track->clipCount())
        emit clipSelected(ref.trackIndex, idx);
}

void TimelinePanel::setLinkPartnersSelected(const ClipRef& seed, bool selected)
{
    if (!m_linkedSelectionEnabled) return;
    if (!m_timeline) return;
    Track* seedTrack = m_timeline->track(seed.trackIndex);
    if (!seedTrack) return;
    size_t seedIdx = seedTrack->findClipIndexById(seed.clipId);
    if (seedIdx >= seedTrack->clipCount()) return;
    const uint64_t linkId = seedTrack->clip(seedIdx)->linkId();
    if (linkId == 0) return;  // unlinked clip — nothing to do

    for (size_t ti = 0; ti < m_timeline->trackCount(); ++ti) {
        Track* tr = m_timeline->track(ti);
        if (!tr) continue;
        for (size_t ci = 0; ci < tr->clipCount(); ++ci) {
            const Clip* c = tr->clip(ci);
            if (!c) continue;
            if (c->linkId() != linkId) continue;
            if (c->id() == seed.clipId) continue;  // skip the seed itself
            ClipRef partner{ ti, c->id() };
            if (selected)
                m_selection.selectClip(partner, /*addToSelection*/ true);
            else
                m_selection.deselectClip(partner);
        }
    }
}

} // namespace rt
