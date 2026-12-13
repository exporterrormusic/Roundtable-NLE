/*
 * TimelineClipWidget.cpp — Clip visual style and painting.
 * Step 12: Timeline Panel — Core UI
 */

#include "widgets/TimelineClipWidget.h"
#include "Theme.h"

#include "timeline/Clip.h"

#include <QPainter>
#include <QPen>

#include <algorithm>

namespace rt {

ClipVisualStyle TimelineClipWidget::defaultStyle(ClipType type)
{
    ClipVisualStyle style;

    const auto& tc = Theme::colors();
    style.selectedBorderColor = tc.clipSelected;
    style.textColor = tc.textBright;

    switch (type)
    {
        case ClipType::Spine:
            style.fillColor   = tc.clipSpine;
            style.borderColor = tc.clipSpine.lighter(130);
            break;
        case ClipType::Video:
            style.fillColor   = tc.clipVideo;
            style.borderColor = tc.clipVideo.lighter(130);
            break;
        case ClipType::Audio:
            style.fillColor   = tc.clipAudio;
            style.borderColor = tc.clipAudio.lighter(130);
            break;
        case ClipType::Title:
            style.fillColor   = tc.clipTitle;
            style.borderColor = tc.clipTitle.lighter(130);
            break;
        case ClipType::Adjustment:
            style.fillColor   = tc.clipAdjustment;
            style.borderColor = tc.clipAdjustment.lighter(130);
            break;
        case ClipType::Image:
            style.fillColor   = tc.warning;
            style.borderColor = tc.warning.lighter(130);
            break;
        case ClipType::Graphic:
            style.fillColor   = tc.clipGraphic;
            style.borderColor = tc.clipGraphic.lighter(130);
            break;
        case ClipType::Sequence:
            style.fillColor   = QColor(123, 104, 238); // mediumslateblue
            style.borderColor = QColor(123, 104, 238).lighter(130);
            break;
        case ClipType::Caption:
            // Teal caption clip with a lighter border (matches other clip
            // types) so the gaps/borders between cues read clearly instead
            // of the default-constructed near-black.
            style.fillColor   = QColor(0x2E, 0x8B, 0x80); // muted teal
            style.borderColor = QColor(0x2E, 0x8B, 0x80).lighter(140);
            break;
        case ClipType::PngPuppet:
            style.fillColor   = QColor(0xC0, 0x5A, 0x8C); // pink puppet
            style.borderColor = QColor(0xC0, 0x5A, 0x8C).lighter(140);
            break;
        case ClipType::TierList:
            style.fillColor   = QColor(0x6E, 0x5A, 0xC0); // indigo tier board
            style.borderColor = QColor(0x6E, 0x5A, 0xC0).lighter(140);
            break;
    }

    return style;
}

QString TimelineClipWidget::typeName(ClipType type)
{
    switch (type)
    {
        case ClipType::Spine:      return QStringLiteral("Spine");
        case ClipType::Video:      return QStringLiteral("Video");
        case ClipType::Audio:      return QStringLiteral("Audio");
        case ClipType::Title:      return QStringLiteral("Title");
        case ClipType::Adjustment: return QStringLiteral("Adjust");
        case ClipType::Image:      return QStringLiteral("Image");
        case ClipType::Graphic:    return QStringLiteral("Graphic");
        case ClipType::Sequence:   return QStringLiteral("Sequence");
        case ClipType::Caption:    return QStringLiteral("Caption");
        case ClipType::PngPuppet:  return QStringLiteral("Puppet");
        case ClipType::TierList:   return QStringLiteral("Tier List");
    }
    return QStringLiteral("Unknown");
}

QChar TimelineClipWidget::typeIcon(ClipType type)
{
    switch (type)
    {
        case ClipType::Spine:      return QChar(0x2666); // ♦
        case ClipType::Video:      return QChar(0x25B6); // ▶
        case ClipType::Audio:      return QChar(0x266B); // ♫
        case ClipType::Title:      return QChar(0x0054); // T
        case ClipType::Adjustment: return QChar(0x2699); // ⚙
        case ClipType::Image:      return QChar(0x25A3); // ▣
        case ClipType::Graphic:    return QChar(0x0047); // G
        case ClipType::Sequence:   return QChar(0x229E); // ⊞ nested
        case ClipType::Caption:    return QChar(0x0043); // C (caption)
        case ClipType::PngPuppet:  return QChar(0x263A); // ☺ puppet face
        case ClipType::TierList:   return QChar(0x25A4); // ▤ tier grid
    }
    return QChar(0x25CF); // ●
}

QString TimelineClipWidget::displayLabel(ClipType type, const QString& label)
{
    // Caption clips show only their text — no leading type-icon letter (which
    // looked like a stray initial in front of each transcript line).
    if (type == ClipType::Caption)
        return label;
    QChar icon = typeIcon(type);
    if (label.isEmpty())
        return QString(icon);
    return QString("%1 %2").arg(icon).arg(label);
}

void TimelineClipWidget::paint(QPainter& painter,
                                const QRectF& rectIn,
                                const ClipVisualStyle& style,
                                const QString& label,
                                bool selected,
                                bool enabled)
{
    if (rectIn.width() < 1.0) return;

    // Qt's raster paint engine silently drops primitives whose DEVICE-space
    // coordinates exceed its internal fixed-point range (~±32767).  The
    // previous fix clamped to a fixed ±16384 in LOGICAL space, which still
    // broke on HiDPI: at 200% display scaling (devicePixelRatio 2) logical
    // 16384 maps to device 32768 — one past the limit — so a project-long
    // clip vanished again at deep zoom near the end of the project.  Clamp
    // to the painter's logical window (the widget being painted) plus a
    // small margin instead: the painter clips to the widget anyway, so the
    // clamp is visually exact and the coordinates stay tiny at any zoom,
    // scroll position, or DPR.  An absolute DPR-scaled bound remains as a
    // fallback for callers with unusual painter windows.
    const QRectF win = painter.window();
    constexpr qreal kMargin = 64.0;  // > borderRadius + selection glow width
    const qreal dpr = std::max<qreal>(1.0, painter.device()->devicePixelRatio());
    const qreal deviceSafe = 30000.0 / dpr;
    const qreal lo = std::max(win.left()  - kMargin, -deviceSafe);
    const qreal hi = std::min(win.right() + kMargin,  deviceSafe);
    QRectF rect = rectIn;
    if (rect.left()  < lo) rect.setLeft(lo);
    if (rect.right() > hi) rect.setRight(hi);
    if (rect.width() < 1.0) return;

    painter.save();

    // Fill
    QColor fill = style.fillColor;
    if (!enabled)
        fill = fill.darker(150);

    // Premiere Pro-style selection: brighten fill + thick glowing border
    if (selected && style.topLabel) {
        painter.setBrush(fill);
        painter.setPen(QPen(style.selectedBorderColor, style.selectedBorderWidth));
    }
    else if (selected)
    {
        QColor selFill = fill.lighter(135);
        painter.setBrush(selFill);

        // Outer glow (semi-transparent, wider stroke)
        QColor glowColor = style.selectedBorderColor;
        glowColor.setAlpha(90);
        painter.setPen(QPen(glowColor, style.selectedBorderWidth + 3.0f));
        painter.drawRoundedRect(rect.adjusted(-1, -1, 1, 1),
                                style.borderRadius + 1, style.borderRadius + 1);

        // Inner solid border
        painter.setPen(QPen(style.selectedBorderColor, style.selectedBorderWidth + 0.5f));
    }
    else
    {
        painter.setBrush(fill);
        painter.setPen(QPen(style.borderColor, style.borderWidth));
    }

    painter.drawRoundedRect(rect, style.borderRadius, style.borderRadius);

    // Selected highlight bar at top (Premiere Pro white accent strip)
    if (selected && !style.topLabel)
    {
        QColor accent = style.selectedBorderColor;
        accent.setAlpha(200);
        painter.setPen(Qt::NoPen);
        painter.setBrush(accent);
        QRectF strip(rect.left() + 2, rect.top() + 1,
                     rect.width() - 4, 3.0);
        painter.drawRoundedRect(strip, 1.5, 1.5);
    }

    // Label
    if (rect.width() >= style.minWidthForLabel && !label.isEmpty())
    {
        painter.setPen(enabled ? style.textColor : style.textColor.darker(130));
        static const QFont clipLabelFont("Segoe UI", 8);
        static const QFont topLabelFont = [] {
            QFont font(QStringLiteral("Segoe UI"));
            font.setPixelSize(11);
            font.setWeight(QFont::Normal);
            return font;
        }();
        painter.setFont(style.topLabel ? topLabelFont : clipLabelFont);

        QRectF textRect = rect.adjusted(style.labelPadding, 2, -style.labelPadding, -2);
        if (style.topLabel && textRect.height() >= 20) {
            textRect.setTop(rect.top() + 2);
            textRect.setHeight(14);
        }
        // Premiere-style: when scrolled deep inside a long clip (head far
        // off-screen left), pin the label to the visible window edge so the
        // clip stays identifiable instead of carrying its name off-screen.
        if (textRect.left() < win.left() + style.labelPadding)
            textRect.setLeft(win.left() + style.labelPadding);
        // Show what fits, ending in "…" when the name is longer than the clip.
        if (textRect.width() > 0)
            painter.drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter,
                             painter.fontMetrics().elidedText(
                                 label, Qt::ElideRight,
                                 static_cast<int>(textRect.width())));
    }

    // Trim handles (thin lines at edges)
    if (rect.width() >= 8.0 && !style.topLabel)
    {
        painter.setPen(QPen(QColor(Theme::colors().textBright.red(), Theme::colors().textBright.green(),
                                      Theme::colors().textBright.blue(), 40), 1.0));
        painter.drawLine(QPointF(rect.left() + 2, rect.top() + 4),
                         QPointF(rect.left() + 2, rect.bottom() - 4));
        painter.drawLine(QPointF(rect.right() - 2, rect.top() + 4),
                         QPointF(rect.right() - 2, rect.bottom() - 4));
    }

    painter.restore();
}
} // namespace rt
