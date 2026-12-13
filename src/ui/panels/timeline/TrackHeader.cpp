/*
 * TrackHeader.cpp - Track header widget extracted from TimelinePanel.cpp.
 */

#include "panels/timeline/TimelinePanel.h"
#include "Theme.h"
#include "WorkspaceTheme.h"
#include "timeline/Track.h"
#include "panels/timeline/TimelinePanelInternal.h"

#include "spdlog/spdlog.h"

#include <QPainter>
#include <QPainterPath>
#include <QMouseEvent>
#include <QContextMenuEvent>
#include <QCursor>
#include <QMenu>
#include <QInputDialog>
#include <QLineEdit>
#include <QColorDialog>
#include <QToolTip>
#include <QApplication>

#include <algorithm>
#include <cmath>

namespace rt {

namespace {

// Keep the controls in the same rectangles used by click and tooltip handling.
void paintCompactControls(QPainter& p, const Track& track, QRect target,
                          QRect lock, QRect mute, QRect solo, QRect sync)
{
    const auto& c = WorkspaceTheme::colors(true);
    const bool targeted = track.isTargeted();
    const auto iconColor = QColor::fromRgb(0xc9c9c9);
    // Leave a quiet hit cue for the edge target, omitting a second blue bar.
    const auto patch = track.color() ? QColor::fromRgba(track.color()) : QColor::fromRgb(0x363636);
    p.fillRect(target.adjusted(3, 7, -4, -7), patch);

    // The name remains the drag/rename surface. Keep user-entered track
    // names, including labels other than the usual V1, A1, etc.
    QFont font(QStringLiteral("Segoe UI"));
    font.setPixelSize(12);
    font.setWeight(QFont::Normal);
    p.setFont(font);
    const QRect nameSpace(lock.right() + 2, lock.top(),
                          sync.left() - lock.right() - 3, lock.height());
    if (nameSpace.width() > 8) {
        const auto name = QString::fromStdString(track.name());
        const auto label = p.fontMetrics().elidedText(name, Qt::ElideRight, nameSpace.width() - 6);
        QRect chip(0, 0, qMin(nameSpace.width(), qMax(28, p.fontMetrics().horizontalAdvance(label) + 8)),
                   qMin(21, nameSpace.height()));
        chip.moveCenter(nameSpace.center());
        p.setPen(Qt::NoPen);
        p.setBrush(targeted ? QColor::fromRgb(0x0060bd) : QColor::fromRgb(0x303030));
        p.drawRoundedRect(chip, 1, 1);
        p.setPen(targeted ? c.textBright : c.text);
        p.drawText(chip, Qt::AlignCenter, label);
    }

    auto beginIcon = [&](QRect button, QColor ink, QColor fill = {}) {
        p.save();
        if (fill.isValid()) {
            p.setPen(Qt::NoPen);
            p.setBrush(fill);
            p.drawRoundedRect(button.adjusted(1, 1, -1, -1), 3, 3);
        }
        p.translate(QRectF(button).center());
        p.setPen(QPen(ink, 1.15, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(Qt::NoBrush);
    };

    beginIcon(lock, track.isLocked() ? c.textBright : iconColor,
              track.isLocked() ? QColor::fromRgb(0x983d40) : QColor{});
    p.drawRoundedRect(QRectF(-4.5, -1, 9, 7), 1, 1);
    QPainterPath shackle;
    shackle.moveTo(-3, -1);
    shackle.lineTo(-3, -3);
    shackle.cubicTo(-3, -7.5, 3, -7.5, 3, -3);
    if (track.isLocked()) shackle.lineTo(3, -1);
    p.drawPath(shackle);
    p.drawLine(QPointF(0, 1.5), QPointF(0, 3));
    p.restore();

    beginIcon(sync, track.isSyncLocked() ? iconColor : c.textSecondary);
    for (int i = 0; i < 2; ++i) {
        p.drawLine(QPointF(-5, -3), QPointF(5, -3));
        p.drawLine(QPointF(2.5, -5.5), QPointF(5, -3));
        p.drawLine(QPointF(2.5, -0.5), QPointF(5, -3));
        p.rotate(180);
    }
    if (!track.isSyncLocked()) p.drawLine(QPointF(-6, 6), QPointF(6, -6));
    p.restore();

    const bool video = track.type() == TrackType::Video;
    beginIcon(mute, track.isMuted() ? c.textBright : iconColor,
              track.isMuted() ? QColor::fromRgb(0x99581a) : QColor{});
    const QRect centered(-10, -10, 20, 20);
    if (video) {
        QPainterPath eye;
        eye.moveTo(-7, 0);
        eye.cubicTo(-3, -6, 3, -6, 7, 0);
        eye.cubicTo(3, 6, -3, 6, -7, 0);
        p.drawPath(eye);
        p.drawEllipse(QPointF(0, 0), 2, 2);
        if (track.isMuted()) p.drawLine(QPointF(-6, 6), QPointF(6, -6));
    } else {
        p.drawText(centered, Qt::AlignCenter, QStringLiteral("M"));
    }
    p.restore();
    beginIcon(solo, track.isSoloed() ? c.textBright : iconColor,
              track.isSoloed() ? QColor::fromRgb(0x26704a) : QColor{});
    p.drawText(centered, Qt::AlignCenter, QStringLiteral("S"));
    p.restore();
}

} // namespace

// ═════════════════════════════════════════════════════════════════════════════
//  TrackHeader
// ═════════════════════════════════════════════════════════════════════════════

TrackHeader::TrackHeader(QWidget* parent)
    : QWidget(parent)
{
    setCursor(Qt::ArrowCursor);
}

TrackHeader::~TrackHeader()
{
    spdlog::info("[LIFECYCLE] TrackHeader destructor entered: this={} m_trackIndex={} m_track={} (class={})", (void*)this, m_trackIndex, (void*)m_track, metaObject() ? metaObject()->className() : "null");
}

void TrackHeader::setTrack(const Track* track, size_t index)
{
    m_track = track;
    m_trackIndex = index;
    update();
}

void TrackHeader::setHeight(float h)
{
    m_height = h;
    setFixedHeight(static_cast<int>(h));
    update();
}

QSize TrackHeader::sizeHint() const
{
    // Use actual width if already laid out, otherwise fall back to default
    int w = width() > 0 ? width() : kHeaderWidth;
    return {w, static_cast<int>(m_height)};
}

void TrackHeader::paintEvent(QPaintEvent* event)
{
    static thread_local int s_paintDepth = 0;
    if (++s_paintDepth > 5) {
        --s_paintDepth;
        QWidget::paintEvent(event);
        return;
    }

    if (!m_track) { --s_paintDepth; return; }

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);

    int w = width();
    int h = height();

    const bool dual = WorkspaceTheme::enabled(this);
    const auto& tc = WorkspaceTheme::colors(dual);

    // ── Divider: flat near-black bar, no label ────────────────────────
    // Dividers are pure visual separators — no labels, ever. Even if a
    // stale Track::name() leaked through from an older project file
    // (e.g. "V3" before the isDivider flag was persisted), we don't
    // render it.
    if (m_track->isDivider()) {
        const QColor divBg = (m_track->color() != 0)
                                 ? QColor::fromRgba(m_track->color())
                                 : QColor(10, 10, 12);   // near-black default
        painter.fillRect(rect(), divBg);

        // Side/top/bottom borders (match other tracks).
        painter.setPen(tc.trackDivider);
        painter.drawLine(w - 1, 0, w - 1, h);
        painter.drawLine(0, 0, w, 0);
        painter.drawLine(0, h - 1, w, h - 1);

        --s_paintDepth;
        return;
    }

    // Background
    QColor bg = (m_track->type() == TrackType::Video)
                    ? tc.trackBg : tc.trackBgAlt;
    if (dual) bg = QColor::fromRgb(0x1e1e1e);
    if (m_track->isCaptionTrack()) {
        const QColor a = tc.accent;  // match the content-area caption tint
        bg = QColor((bg.red()   * 65 + a.red()   * 35) / 100,
                    (bg.green() * 65 + a.green() * 35) / 100,
                    (bg.blue()  * 65 + a.blue()  * 35) / 100);
    }
    painter.fillRect(rect(), bg);

    // Right border
    painter.setPen(dual ? QColor::fromRgb(0x303030) : tc.trackDivider);
    painter.drawLine(w - 1, 0, w - 1, h);

    // Bottom border — thick accent under the caption track to set it apart.
    if (m_track->isCaptionTrack())
        painter.setPen(QPen(tc.accent, 2));
    painter.drawLine(0, h - 1, w, h - 1);
    painter.setPen(tc.trackDivider);

    if (dual) {
        paintCompactControls(painter, *m_track, targetButtonRect(), lockButtonRect(),
                             muteButtonRect(), soloButtonRect(), syncLockButtonRect());
        --s_paintDepth;
        return;
    }

    // Targeting indicator (left edge patch)
    {
        QRect tgtRect = targetButtonRect();
        bool targeted = m_track->isTargeted();
        QColor patchColor;
        if (m_track->color() != 0) {
            patchColor = targeted ? QColor::fromRgba(m_track->color())
                                  : QColor::fromRgba(m_track->color()).darker(200);
        } else if (m_track->type() == TrackType::Video) {
            patchColor = targeted ? tc.accent : tc.surface2;
        } else {
            patchColor = targeted ? tc.success : tc.surface2;
        }
        painter.setPen(Qt::NoPen);
        painter.setBrush(patchColor);
        painter.drawRect(tgtRect);
    }

    // Track label - centered horizontally, vertically centered with buttons as a group
    painter.setPen(tc.textPrimary);
    QFont labelFont("Segoe UI", 10, QFont::Bold);
    painter.setFont(labelFont);
    int labelLeft = 14;
    // When buttons are beside label (short track), leave room on right
    bool shortTrack = (h < 22 + 20 + 4);
    int labelRight = shortTrack ? std::max(4, lockButtonRect().x() - 2) : (w - 4);

    // Calculate vertical offset to center the label+button block
    int yOff = contentYOffset();
    int labelH = shortTrack ? h : std::min(h, 22);
    int labelY = shortTrack ? 0 : yOff;
    painter.drawText(QRect(labelLeft, labelY, labelRight - labelLeft, labelH),
                     Qt::AlignVCenter | Qt::AlignHCenter,
                     QString::fromStdString(m_track->name()));

    // Buttons - always drawn (wrapping layout handles fit)
    {
        QFont btnFont("Segoe UI", 8, QFont::DemiBold);
        painter.setFont(btnFont);

        auto drawButton = [&](const QRect& r, const QString& text, bool active, QColor activeColor)
        {
            if (r.right() > w || r.bottom() > h) return; // skip if outside widget
            painter.setPen(Qt::NoPen);
            painter.setBrush(active ? activeColor : tc.surface3);
            painter.drawRoundedRect(r, 3, 3);
            painter.setPen(active ? tc.textBright : tc.textDisabled);
            painter.drawText(r, Qt::AlignCenter, text);
        };

        QString muteLabel = (m_track->type() == TrackType::Video)
                             ? QStringLiteral("V")
                             : QStringLiteral("M");
        drawButton(lockButtonRect(),     QStringLiteral("L"),  m_track->isLocked(),    tc.error);
        drawButton(muteButtonRect(),     muteLabel,            m_track->isMuted(),     tc.warning);
        drawButton(soloButtonRect(),     QStringLiteral("S"),  m_track->isSoloed(),    tc.success);
        drawButton(syncLockButtonRect(), QStringLiteral("SL"), m_track->isSyncLocked(), tc.accent);
    }

    --s_paintDepth;
}

bool TrackHeader::event(QEvent* e)
{
    // Keep the grip/reorder cursor throughout a grab, including when it
    // leaves the row. Re-evaluate the release point before a reorder can
    // replace this header. Hit priority matches mousePressEvent below.
    const bool released = e->type() == QEvent::MouseButtonRelease &&
                          static_cast<QMouseEvent*>(e)->button() == Qt::LeftButton;
    const bool hovering = !m_resizeDragging && !m_reorderActive;
    if (released || (hovering && (e->type() == QEvent::Enter || e->type() == QEvent::MouseMove ||
                                  e->type() == QEvent::MouseButtonPress))) {
        const auto pos = static_cast<QSinglePointEvent*>(e)->position().toPoint();
        auto shape = Qt::ArrowCursor;
        if (m_track && rect().contains(pos)) {
            if (m_track->isDivider()) {
                if (!m_track->isPermanentDivider()) shape = Qt::OpenHandCursor;
            } else if (pos.y() >= height() - kResizeGripHeight) {
                shape = Qt::SplitVCursor;
            } else if (targetButtonRect().contains(pos) || lockButtonRect().contains(pos) ||
                       muteButtonRect().contains(pos) || soloButtonRect().contains(pos) ||
                       syncLockButtonRect().contains(pos)) {
                shape = Qt::PointingHandCursor;
            } else if (!m_track->isCaptionTrack()) {
                shape = Qt::OpenHandCursor;
            }
        }
        if (cursor().shape() != shape) setCursor(shape);
    } else if (hovering && e->type() == QEvent::Leave) {
        setCursor(Qt::ArrowCursor);
    }

    if (e->type() == QEvent::ToolTip && m_track) {
        auto* he = static_cast<QHelpEvent*>(e);
        QPoint pos = he->pos();
        QString tip;
        if (lockButtonRect().contains(pos))
            tip = m_track->isLocked() ? "Unlock Track" : "Lock Track";
        else if (muteButtonRect().contains(pos))
            tip = m_track->isMuted() ? (m_track->type() == TrackType::Video ? "Show Track" : "Unmute Track")
                                     : (m_track->type() == TrackType::Video ? "Hide Track" : "Mute Track");
        else if (soloButtonRect().contains(pos))
            tip = m_track->isSoloed() ? "Unsolo Track" : "Solo Track";
        else if (syncLockButtonRect().contains(pos))
            tip = m_track->isSyncLocked() ? "Disable Sync Lock" : "Enable Sync Lock";
        else if (targetButtonRect().contains(pos))
            tip = m_track->isTargeted() ? "Untarget Track" : "Target Track";

        if (!tip.isEmpty()) {
            QToolTip::showText(he->globalPos(), tip, this);
            return true;
        }
        QToolTip::hideText();
        e->ignore();
        return true;
    }
    return QWidget::event(e);
}

void TrackHeader::resizeEvent(QResizeEvent* event)
{
    static thread_local bool s_inResize = false;
    if (s_inResize) {
        QWidget::resizeEvent(event);
        return;
    }
    s_inResize = true;

    // Button positions are computed dynamically from width()/height(),
    // so any size change must trigger a repaint to reflow the layout.
    QWidget::resizeEvent(event);
    update();

    s_inResize = false;
}

void TrackHeader::mousePressEvent(QMouseEvent* event)
{
    if (!m_track || event->button() != Qt::LeftButton) return;

    QPoint pos = event->pos();

    // Check if click is on the bottom resize grip.
    // Dividers are too short (≈15 px) for a grip zone to be meaningful —
    // any click would land in it and turn reorder drags into resize drags,
    // which is why dragging a divider was growing it instead of moving it.
    if (!m_track->isDivider() && pos.y() >= height() - kResizeGripHeight) {
        m_resizeDragging = true;
        m_resizeDragStartY = event->globalPosition().toPoint().y();
        m_resizeDragStartHeight = m_height;
        setCursor(Qt::SplitVCursor);
        event->accept();
        return;
    }

    // Dividers: any press (not resize) begins reorder drag — EXCEPT for
    // the permanent V/A boundary divider, which is locked in place.
    if (m_track->isDivider()) {
        if (m_track->isPermanentDivider()) {
            event->accept();
            return;
        }
        m_reorderPressed = true;
        m_reorderActive = false;
        m_reorderPressGlobal = event->globalPosition().toPoint();
        event->accept();
        return;
    }

    if (targetButtonRect().contains(pos))
        emit targetToggled(m_trackIndex, !m_track->isTargeted());
    else if (lockButtonRect().contains(pos))
        emit lockToggled(m_trackIndex, !m_track->isLocked());
    else if (muteButtonRect().contains(pos))
        emit muteToggled(m_trackIndex, !m_track->isMuted());
    else if (soloButtonRect().contains(pos))
        emit soloToggled(m_trackIndex, !m_track->isSoloed());
    else if (syncLockButtonRect().contains(pos))
        emit syncLockToggled(m_trackIndex, !m_track->isSyncLocked());
    else if (m_track->isCaptionTrack()) {
        // The caption (subtitle) track is pinned at the top and cannot be
        // reordered — swallow the press without arming a drag.
        event->accept();
    }
    else {
        // Click landed on the label / blank area → arm a reorder drag.
        m_reorderPressed = true;
        m_reorderActive = false;
        m_reorderPressGlobal = event->globalPosition().toPoint();
        event->accept();
    }
}

void TrackHeader::mouseMoveEvent(QMouseEvent* event)
{
    if (m_resizeDragging) {
        int dy = event->globalPosition().toPoint().y() - m_resizeDragStartY;
        float newHeight = std::clamp(m_resizeDragStartHeight + static_cast<float>(dy),
                                     kMinTrackHeight, kMaxTrackHeight);
        m_height = newHeight;
        setFixedHeight(static_cast<int>(newHeight));
        emit heightChanged(m_trackIndex, newHeight);
        event->accept();
        return;
    }

    // Promote pending press into an active reorder drag once past threshold
    if (m_reorderPressed) {
        QPoint gp = event->globalPosition().toPoint();
        if (!m_reorderActive) {
            if ((gp - m_reorderPressGlobal).manhattanLength()
                    >= QApplication::startDragDistance()) {
                m_reorderActive = true;
                setCursor(Qt::ClosedHandCursor);
                emit reorderDragStarted(m_trackIndex);
            }
        }
        if (m_reorderActive) {
            emit reorderDragMoved(m_trackIndex, gp);
            event->accept();
            return;
        }
    }
}

void TrackHeader::mouseReleaseEvent(QMouseEvent* event)
{
    if (m_resizeDragging && event->button() == Qt::LeftButton) {
        m_resizeDragging = false;
        event->accept();
        return;
    }

    if (m_reorderPressed && event->button() == Qt::LeftButton) {
        bool wasActive = m_reorderActive;
        QPoint gp = event->globalPosition().toPoint();
        m_reorderPressed = false;
        m_reorderActive = false;
        if (wasActive) {
            emit reorderDragFinished(m_trackIndex, gp, true);
            event->accept();
            return;
        }
    }
}

void TrackHeader::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (!m_track) return;
    if (m_track->isDivider()) return;  // dividers have no collapse/buttons

    QPoint pos = event->pos();

    // If double-click is on a button, treat as a second press instead of collapse
    if (targetButtonRect().contains(pos) ||
        lockButtonRect().contains(pos) ||
        muteButtonRect().contains(pos) ||
        soloButtonRect().contains(pos) ||
        syncLockButtonRect().contains(pos))
    {
        mousePressEvent(event);
        return;
    }

    emit collapseToggled(m_trackIndex, !m_track->isCollapsed());
}

void TrackHeader::contextMenuEvent(QContextMenuEvent* event)
{
    if (!m_track) return;

    // Dividers: minimal menu — Add/Delete only. The permanent V/A
    // boundary divider hides "Delete Divider" (it's auto-managed and
    // can't be removed by hand).
    if (m_track->isDivider()) {
        QMenu dm(this);
        QMenu* addMenu = dm.addMenu("Add Track");
        QAction* aV  = addMenu->addAction("Add Video Track");
        QAction* aA  = addMenu->addAction("Add Audio Track");
        QAction* aD  = addMenu->addAction("Add Divider");
        QAction* aDel = m_track->isPermanentDivider()
                            ? nullptr
                            : dm.addAction("Delete Divider");
        QAction* chosen = dm.exec(event->globalPos());
        if      (chosen == aV)   emit addTrackRequested(true, true, m_trackIndex);
        else if (chosen == aA)   emit addTrackRequested(false, true, m_trackIndex);
        else if (chosen == aD)   emit addDividerRequested(true, m_trackIndex);
        else if (aDel && chosen == aDel) emit deleteTrackRequested(m_trackIndex);
        return;
    }

    QMenu menu(this);

    QAction* renameAction = menu.addAction("Rename Track...");
    QAction* collapseAction = menu.addAction(
        m_track->isCollapsed() ? "Expand Track" : "Collapse Track");
    // Track (bus) audio effects: reverb / echo tails that outlast clips.
    QAction* audioFxAction = m_track->type() == TrackType::Audio
        ? menu.addAction(m_track->audioFx().empty() ? "Track Audio Effects..."
                                                    : "Track Audio Effects (on)...")
        : nullptr;

    menu.addSeparator();

    QMenu* addMenu = menu.addMenu("Add Track");
    QAction* addVideoTrack = addMenu->addAction("Add Video Track");
    QAction* addAudioTrack = addMenu->addAction("Add Audio Track");
    QAction* addDividerTrack = addMenu->addAction("Add Divider");

    // The caption track is pinned/auto-managed — it can't be deleted by hand.
    QAction* deleteAction = m_track->isCaptionTrack()
                                ? nullptr
                                : menu.addAction("Delete Track");

    menu.addSeparator();

    QMenu* sizeMenu = menu.addMenu("Track Size");
    QAction* sizeSmall  = sizeMenu->addAction("Small (30)");
    QAction* sizeMedium = sizeMenu->addAction("Medium (60)");
    QAction* sizeLarge  = sizeMenu->addAction("Large (100)");
    QAction* sizeXL     = sizeMenu->addAction("Extra Large (150)");

    menu.addSeparator();

    QMenu* colorMenu = menu.addMenu("Track Color");
    QAction* colorMango   = colorMenu->addAction("Mango");
    QAction* colorForest  = colorMenu->addAction("Forest");
    QAction* colorCerulean = colorMenu->addAction("Cerulean");
    QAction* colorIris    = colorMenu->addAction("Iris");
    QAction* colorRose    = colorMenu->addAction("Rose");
    QAction* colorCustom  = colorMenu->addAction("Custom...");
    colorMenu->addSeparator();
    QAction* colorClear   = colorMenu->addAction("Clear Color");

    QAction* chosen = menu.exec(event->globalPos());
    if (chosen == renameAction) {
        bool ok = false;
        QString newName = QInputDialog::getText(
            this, "Rename Track",
            "Track name:",
            QLineEdit::Normal,
            QString::fromStdString(m_track->name()),
            &ok);
        if (ok && !newName.isEmpty()) {
            emit trackRenamed(m_trackIndex, newName);
        }
    }
    else if (chosen == addVideoTrack) { emit addTrackRequested(true, true, m_trackIndex); }
    else if (chosen == addAudioTrack) { emit addTrackRequested(false, true, m_trackIndex); }
    else if (chosen == addDividerTrack) { emit addDividerRequested(true, m_trackIndex); }
    else if (deleteAction && chosen == deleteAction)  { emit deleteTrackRequested(m_trackIndex); }
    else if (chosen == collapseAction) { emit collapseToggled(m_trackIndex, !m_track->isCollapsed()); }
    else if (audioFxAction && chosen == audioFxAction) { emit trackAudioFxRequested(m_trackIndex); }
    else if (chosen == sizeSmall)  { emit trackSizePresetRequested(m_trackIndex, 30.0f); }
    else if (chosen == sizeMedium) { emit trackSizePresetRequested(m_trackIndex, 60.0f); }
    else if (chosen == sizeLarge)  { emit trackSizePresetRequested(m_trackIndex, 100.0f); }
    else if (chosen == sizeXL)     { emit trackSizePresetRequested(m_trackIndex, 150.0f); }
    else if (chosen == colorMango)   { const_cast<Track*>(m_track)->setColor(0xFFFF9800); update(); }
    else if (chosen == colorForest)  { const_cast<Track*>(m_track)->setColor(0xFF4CAF50); update(); }
    else if (chosen == colorCerulean){ const_cast<Track*>(m_track)->setColor(0xFF2196F3); update(); }
    else if (chosen == colorIris)    { const_cast<Track*>(m_track)->setColor(0xFF9C27B0); update(); }
    else if (chosen == colorRose)    { const_cast<Track*>(m_track)->setColor(0xFFE91E63); update(); }
    else if (chosen == colorCustom) {
        QColor initial = m_track->color() != 0 ? QColor::fromRgba(m_track->color()) : Qt::white;
        QColor picked = QColorDialog::getColor(initial, this, "Track Color");
        if (picked.isValid()) {
            const_cast<Track*>(m_track)->setColor(picked.rgba());
            update();
        }
    }
    else if (chosen == colorClear)   { const_cast<Track*>(m_track)->setColor(0); update(); }
}

QRect TrackHeader::targetButtonRect() const
{
    return QRect(0, 0, 10, height());
}

// Calculate total content height (label + button rows) and vertical offset to center it.
int TrackHeader::contentYOffset() const
{
    static constexpr int labelH = 22;
    static constexpr int bh = 20;
    static constexpr int gapY = 2;
    static constexpr int numButtons = 4;
    static constexpr int bw = 26;
    static constexpr int gapX = 3;
    static constexpr int leftPad = 12;

    int w = width();
    int h = height();

    if (h < labelH + bh + 4) return 0; // short track, no offset

    int availW = w - leftPad - 4;
    int colsPerRow = std::max(1, (availW + gapX) / (bw + gapX));
    if (colsPerRow > numButtons) colsPerRow = numButtons;
    int numRows = (numButtons + colsPerRow - 1) / colsPerRow;

    int contentH = labelH + numRows * bh + (numRows - 1) * gapY;
    return std::max(0, (h - contentH) / 2);
}

// Button layout: wraps to multiple rows when width is narrow.
// Buttons are centered horizontally within the available width.
// When track is short, buttons sit beside the label instead of below.
QRect TrackHeader::buttonRect(int index) const
{
    if (WorkspaceTheme::enabled(this)) {
        // Lock | track name | sync lock | mute/visibility | solo.
        // Leave the existing edge patch and lower resize grip unobstructed.
        const int side = width() >= 180 ? 25 : 22;
        const int bh = qBound(1, height() - kResizeGripHeight, 25);
        const int x[] = {11, width() - 2 * side - 3, width() - side - 3,
                         width() - 3 * side - 3};
        const int y = qMax(0, qMin((height() - bh) / 2, height() - kResizeGripHeight - bh));
        return QRect(x[index], y, side, bh);
    }
    static constexpr int bw = 26;
    static constexpr int bh = 20;
    static constexpr int gapX = 3;
    static constexpr int gapY = 2;
    static constexpr int labelH = 22;
    static constexpr int numButtons = 4;
    static constexpr int leftPad = 12; // left padding past target indicator

    int w = width();
    int h = height();

    // Available width for buttons (after target indicator + padding)
    int availW = w - leftPad - 4; // 4px right padding

    // If track is short (collapsed or small), put buttons to the right of the label
    if (h < labelH + bh + 4) {
        int totalBtnW = numButtons * bw + (numButtons - 1) * gapX;
        int startX = w - totalBtnW - 4;
        if (startX < leftPad + 20) startX = leftPad + 20;
        int y = std::max(0, (h - bh) / 2);
        return QRect(startX + index * (bw + gapX), y, bw, bh);
    }

    // Normal: buttons below the label, wrapping to rows, centered
    int colsPerRow = std::max(1, (availW + gapX) / (bw + gapX));
    if (colsPerRow > numButtons) colsPerRow = numButtons;

    int row = index / colsPerRow;
    int col = index % colsPerRow;

    // How many buttons in this row?
    int buttonsThisRow = std::min(colsPerRow, numButtons - row * colsPerRow);
    int rowWidth = buttonsThisRow * bw + (buttonsThisRow - 1) * gapX;

    // Center the row within available width
    int rowStartX = leftPad + (availW - rowWidth) / 2;

    // Vertical offset to center the whole label+buttons block
    int yOff = contentYOffset();

    int x = rowStartX + col * (bw + gapX);
    int y = yOff + labelH + row * (bh + gapY);

    return QRect(x, y, bw, bh);
}

QRect TrackHeader::lockButtonRect() const     { return buttonRect(0); }
QRect TrackHeader::muteButtonRect() const     { return buttonRect(1); }
QRect TrackHeader::soloButtonRect() const     { return buttonRect(2); }
QRect TrackHeader::syncLockButtonRect() const { return buttonRect(3); }

} // namespace rt
