/*
 * SafeMarginsPaint.h - The one safe-margins overlay drawn by every monitor.
 *
 * Premiere-style: action safe (5% inset) and title safe (10% inset)
 * boxes, a tick at the centre of each side of the outer box marking the
 * frame's horizontal and vertical centre, and a small cross at the frame
 * centre. Program Monitor, Source Monitor and the COMPOSE spine preview
 * all call this so the guides look the same everywhere.
 */
#pragma once

#include "Theme.h"

#include <QPainter>
#include <QPen>
#include <QRectF>

#include <algorithm>

namespace rt::safemargins {

/// Draws the safe-margin guides over @p frame (the frame's on-screen rect).
/// Leaves the painter's pen and brush changed.
inline void paint(QPainter& painter, const QRectF& frame)
{
    if (frame.isEmpty()) return;

    QColor colour = Theme::colors().textPrimary;
    colour.setAlpha(80);
    painter.setBrush(Qt::NoBrush);

    const double w = frame.width();
    const double h = frame.height();

    // Action safe (90% — 5% inset on each side)
    const QRectF actionSafe = frame.adjusted(w * 0.05, h * 0.05, -w * 0.05, -h * 0.05);
    // Title safe (80% — 10% inset on each side)
    const QRectF titleSafe  = frame.adjusted(w * 0.10, h * 0.10, -w * 0.10, -h * 0.10);

    painter.setPen(QPen(colour, 1, Qt::DashLine));
    painter.drawRect(actionSafe);
    painter.drawRect(titleSafe);

    // Centre marks, solid so they read against the dashed boxes. Each side
    // of the action-safe box gets a tick at its midpoint that crosses the
    // box line: out halfway to the frame edge, in as far as the title-safe
    // box.
    painter.setPen(QPen(colour, 1, Qt::SolidLine));
    const double cx = frame.center().x();
    const double cy = frame.center().y();
    const double outX = w * 0.025, inX = w * 0.05;   // horizontal tick reach
    const double outY = h * 0.025, inY = h * 0.05;   // vertical tick reach

    painter.drawLine(QPointF(cx, actionSafe.top() - outY),    QPointF(cx, actionSafe.top() + inY));
    painter.drawLine(QPointF(cx, actionSafe.bottom() + outY), QPointF(cx, actionSafe.bottom() - inY));
    painter.drawLine(QPointF(actionSafe.left() - outX, cy),   QPointF(actionSafe.left() + inX, cy));
    painter.drawLine(QPointF(actionSafe.right() + outX, cy),  QPointF(actionSafe.right() - inX, cy));

    // Centre cross, scaled with the frame but kept legible at small sizes.
    const double cross = std::clamp(std::min(w, h) * 0.02, 4.0, 12.0);
    painter.drawLine(QPointF(cx - cross, cy), QPointF(cx + cross, cy));
    painter.drawLine(QPointF(cx, cy - cross), QPointF(cx, cy + cross));
}

} // namespace rt::safemargins
