/*
 * TimelineRuler.cpp — Timecode ruler widget.
 * Step 12: Timeline Panel — Core UI
 */

#include "widgets/TimelineRuler.h"
#include "Theme.h"
#include "WorkspaceTheme.h"

#include "timeline/TimelineLayoutEngine.h"
#include "timeline/Marker.h"

#include <spdlog/spdlog.h>

#include <QPainter>
#include <QMouseEvent>

#include <chrono>
#include <cmath>

namespace rt {

TimelineRuler::TimelineRuler(QWidget* parent)
    : QWidget(parent)
{
    setFixedHeight(kRulerHeight);
    setMouseTracking(true);
    // The ruler always seeks, independently of the current track tool.
    setCursor(Qt::ArrowCursor);
    setFocusPolicy(Qt::ClickFocus);

    m_font = QFont("Segoe UI");
    m_font.setPixelSize(11);

    m_majorPen = QPen(Theme::colors().textPrimary, 1.0);
    m_minorPen = QPen(Theme::colors().textDisabled, 1.0);
}

void TimelineRuler::setLayoutEngine(const TimelineLayoutEngine* engine)
{
    m_engine = engine;
    setCursor(m_engine ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update();
}

void TimelineRuler::setPlayheadTick(int64_t tick)
{
    if (m_playheadTick == tick) return;
    m_playheadTick = tick;

    // Erase strip at the LAST PAINTED pixel position (immune to zoom changes)
    // and schedule strip at the new position.
    if (m_engine) {
        auto scheduleStripPx = [this](double px) {
            if (px >= -10 && px <= width() + 10) {
                int x = std::max(0, static_cast<int>(px) - 8);
                update(QRect(x, 0, 17, height()));
            }
        };
        scheduleStripPx(m_lastPaintedPlayheadPx);  // erase where it was actually drawn
        scheduleStripPx(m_engine->timeToPixelX(tick));  // draw new
    } else {
        update();
    }
}

void TimelineRuler::setInOutRange(int64_t inTick, int64_t outTick)
{
    m_inPoint = inTick;
    m_outPoint = outTick;
    update();
}

void TimelineRuler::clearInOutRange()
{
    m_inPoint = -1;
    m_outPoint = -1;
    update();
}

void TimelineRuler::setMarkers(const std::vector<Marker>* markers)
{
    m_markers = markers;
    update();
}

void TimelineRuler::setRenderBar(std::vector<RenderBarSegment> segments)
{
    m_renderBar = std::move(segments);
    update();
}

void TimelineRuler::clearRenderBar()
{
    m_renderBar.clear();
    update();
}

QSize TimelineRuler::sizeHint() const
{
    return {400, kRulerHeight};
}

QSize TimelineRuler::minimumSizeHint() const
{
    return {100, kRulerHeight};
}

void TimelineRuler::paintEvent(QPaintEvent* event)
{
    static thread_local int s_paintDepth = 0;
    if (++s_paintDepth > 5) {
        --s_paintDepth;
        QWidget::paintEvent(event);
        return;
    }
    if (!m_engine) { --s_paintDepth; return; }

    auto rulerT0 = std::chrono::steady_clock::now();

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, false);
    const bool dual = WorkspaceTheme::enabled(this);
    QFont rulerFont = m_font;
    if (dual) {
        rulerFont.setFamily(QStringLiteral("Segoe UI"));
        rulerFont.setPixelSize(11);
        rulerFont.setWeight(QFont::Normal);
    }
    painter.setFont(rulerFont);

    int w = width();
    int h = height();

    const auto& tc = WorkspaceTheme::colors(dual);

    // Background
    painter.fillRect(rect(), dual ? QColor::fromRgb(0x1e1e1e) : tc.surface0);

    // Bottom border line
    painter.setPen(dual ? QColor::fromRgb(0x303030) : tc.trackDivider);
    painter.drawLine(0, h - 1, w, h - 1);

    // The optional layout puts the render bar next to the clips, leaving
    // room for the playhead and labels at the top of the ruler.
    if (!m_renderBar.empty()) {
        const int barHeight = dual ? 2 : 4;
        for (const auto& seg : m_renderBar) {
            double x0 = m_engine->timeToPixelX(seg.startTick);
            double x1 = m_engine->timeToPixelX(seg.endTick);
            if (x1 < 0 || x0 > w) continue;
            QColor barColor;
            switch (seg.status) {
                case RenderBarStatus::NeedsRender: barColor = QColor(0xCC, 0x33, 0x33); break;
                case RenderBarStatus::Mixed:       barColor = QColor(0xCC, 0xCC, 0x33); break;
                case RenderBarStatus::Cached:      barColor = QColor(0x33, 0xCC, 0x33); break;
                case RenderBarStatus::RealTime:    barColor = QColor(0x33, 0xCC, 0x33, 0x80); break;
                default: continue;
            }
            painter.fillRect(QRectF(x0, dual ? h - barHeight : 0, x1 - x0, barHeight), barColor);
        }
    }

    // ── In/out range highlight (Premiere Pro style) ────────────────
    if (m_inPoint >= 0 || m_outPoint >= 0)
    {
        double inX  = (m_inPoint >= 0)  ? m_engine->timeToPixelX(m_inPoint)  : 0.0;
        double outX = (m_outPoint >= 0) ? m_engine->timeToPixelX(m_outPoint) : static_cast<double>(w);

        // Dim the regions OUTSIDE the in/out range
        QColor dimOverlay(0, 0, 0, 100);

        if (m_inPoint >= 0 && inX > 0)
            painter.fillRect(QRectF(0, 0, inX, h), dimOverlay);

        if (m_outPoint >= 0 && outX < w)
            painter.fillRect(QRectF(outX, 0, w - outX, h), dimOverlay);

        // In-point — thin 1px accent line only (Premiere style, no brackets/arrows)
        if (m_inPoint >= 0)
        {
            double ix = m_engine->timeToPixelX(m_inPoint);
            painter.setPen(QPen(tc.accent, 1.0));
            painter.drawLine(QPointF(ix, 0), QPointF(ix, h));
        }

        // Out-point — thin 1px accent line only
        if (m_outPoint >= 0)
        {
            double ox = m_engine->timeToPixelX(m_outPoint);
            painter.setPen(QPen(tc.accent, 1.0));
            painter.drawLine(QPointF(ox, 0), QPointF(ox, h));
        }
    }

    // Ruler marks
    auto marks = m_engine->computeRulerMarks();
    const QPen majorPen = dual ? QPen(QColor::fromRgb(0x8a8a8a)) : m_majorPen;
    const QPen minorPen = dual ? QPen(QColor::fromRgb(0x606060)) : m_minorPen;
    const int tickEnd = dual ? h - 5 : h - 1;
    // Keep the same tick positions at every zoom. Only expand the labels
    // when adjacent major marks can accommodate the full timecode.
    double labelRoom = w;
    if (dual) {
        const RulerMark* first = nullptr;
        for (const auto& mark : marks) {
            if (!mark.isMajor) continue;
            if (first) {
                labelRoom = m_engine->timeToPixelX(mark.tick) - m_engine->timeToPixelX(first->tick);
                break;
            }
            first = &mark;
        }
    }
    for (const auto& mark : marks)
    {
        double px = m_engine->timeToPixelX(mark.tick);

        if (mark.isMajor)
        {
            painter.setPen(majorPen);
            painter.drawLine(QPointF(px, dual ? tickEnd - 8 : h * 0.3), QPointF(px, tickEnd));

            if (!mark.label.empty())
            {
                painter.setPen(dual ? QColor::fromRgb(0xbcbcbc) : tc.textSecondary);
                QString text = QString::fromStdString(mark.label);
                if (dual) {
                    const auto full = QString::fromStdString(m_engine->formatTimecode(mark.tick));
                    if (labelRoom >= painter.fontMetrics().horizontalAdvance(full) + 12)
                        text = full;
                }
                painter.drawText(QPointF(px + (dual ? 5 : 4),
                                         (dual ? 9.0 : h * 0.35) + painter.fontMetrics().ascent()), text);
            }
        }
        else
        {
            painter.setPen(minorPen);
            painter.drawLine(QPointF(px, dual ? tickEnd - 5 : h * 0.65), QPointF(px, tickEnd));
        }
    }

    // Markers (small colored triangles along the bottom edge of the ruler)
    if (m_markers && !m_markers->empty())
    {
        for (const auto& marker : *m_markers)
        {
            double mx = m_engine->timeToPixelX(marker.time);
            if (mx < -8 || mx > w + 8) continue;

            QColor mc = QColor::fromRgba(marker.color);
            painter.setPen(Qt::NoPen);
            painter.setBrush(mc);

            // Small downward-pointing triangle at bottom of ruler
            QPolygonF tri;
            tri << QPointF(mx - 4, h - 8)
                << QPointF(mx + 4, h - 8)
                << QPointF(mx, h - 1);
            painter.drawPolygon(tri);

            // Draw label if there's room
            if (!marker.label.empty()) {
                painter.setPen(mc.lighter(150));
                QFont mf("Segoe UI", 7);
                painter.setFont(mf);
                painter.drawText(QPointF(mx + 5, h - 2),
                                 QString::fromStdString(marker.label));
                painter.setFont(rulerFont); // restore
            }
        }
    }

    // Playhead triangle
    {
        double px = m_engine->timeToPixelX(m_playheadTick);
        m_lastPaintedPlayheadPx = px;  // track for correct dirty-rect erase
        painter.setPen(Qt::NoPen);
        const QColor playhead = dual ? tc.dockTitleActive : tc.playhead;
        painter.setBrush(playhead);

        QPolygonF triangle;
        triangle << QPointF(px - 6, 0) << QPointF(px + 6, 0);
        if (dual)
            triangle << QPointF(px + 6, 7) << QPointF(px, 13) << QPointF(px - 6, 7);
        else
            triangle << QPointF(px, 10);
        painter.drawPolygon(triangle);

        // Playhead line
        painter.setPen(QPen(playhead, dual ? 2.0 : 1.0));
        painter.drawLine(QPointF(px, 10), QPointF(px, h));
    }

    // ── Ruler paint perf logging ────────────────────────────────────────
    {
        double rulerMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - rulerT0).count();
        if (rulerMs > 4.0) {
            spdlog::info("[PERF] Ruler::paintEvent: {:.1f}ms  marks={}",
                         rulerMs, marks.size());
        }
    }

    --s_paintDepth;
}

void TimelineRuler::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton)
    {
        m_scrubbing = true;
        if (m_engine) setCursor(Qt::SizeHorCursor);
        scrubToPosition(event->pos().x());
    }
}

void TimelineRuler::mouseMoveEvent(QMouseEvent* event)
{
    if (m_scrubbing)
    {
        scrubToPosition(event->pos().x());
    }
}

void TimelineRuler::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton)
    {
        m_scrubbing = false;
        setCursor(m_engine ? Qt::PointingHandCursor : Qt::ArrowCursor);
    }
}

void TimelineRuler::scrubToPosition(int x)
{
    if (!m_engine) return;
    // Park on the start of the frame under the cursor, like other NLEs:
    // the picture is the same, and edits at the playhead stay frame-exact.
    const int64_t tick = m_engine->frameStartAt(
        m_engine->pixelXToTime(static_cast<double>(x)));
    m_playheadTick = tick;
    update();
    emit playheadScrubbed(tick);
}

} // namespace rt
