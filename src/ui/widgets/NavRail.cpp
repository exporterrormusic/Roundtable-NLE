/*
 * NavRail.cpp — The sidebar that switches between the main pages.
 */

#include "widgets/NavRail.h"

#include "WorkspaceTheme.h"

#include <QFocusEvent>
#include <QFontMetricsF>
#include <QPainter>
#include <QPainterPath>
#include <QStringList>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>

namespace rt {
namespace {

// Drawn as lines in a 24 x 24 space so they stay sharp at any size.
void drawNavIcon(QPainter& painter, NavRail::Icon icon)
{
    switch (icon) {
    case NavRail::Icon::Projects: {
        QPainterPath folder;
        folder.moveTo(2, 19);
        folder.lineTo(2, 5); folder.lineTo(9, 5);
        folder.lineTo(12, 8); folder.lineTo(20, 8);
        folder.lineTo(20, 11);
        folder.moveTo(2, 19); folder.lineTo(5, 11);
        folder.lineTo(22, 11); folder.lineTo(19, 19);
        folder.lineTo(2, 19);
        painter.drawPath(folder);
        break;
    }
    case NavRail::Icon::Characters:
        painter.drawEllipse(QPointF(12, 7), 4, 4);
        painter.drawArc(QRectF(4, 14, 16, 13), 0, 180 * 16);
        break;
    case NavRail::Icon::ShotComposer:
        painter.drawRoundedRect(QRectF(2, 6, 20, 14), 1.5, 1.5);
        painter.drawLine(2, 10, 22, 10);
        for (const int x : {5, 11, 17})
            painter.drawLine(x, 10, x + 3, 6);
        break;
    case NavRail::Icon::ScriptSync: {
        constexpr int bars[] = {3, 7, 10, 5, 8, 4};
        for (int i = 0; i < 6; ++i)
            painter.drawLine(2 + 4*i, 12 - bars[i], 2 + 4*i, 12 + bars[i]);
        break;
    }
    case NavRail::Icon::ComfyUI:
        painter.drawLine(8, 7, 12, 7);
        painter.drawLine(12, 7, 12, 17);
        painter.drawLine(12, 12, 16, 12);
        painter.drawLine(8, 17, 12, 17);
        for (const auto& p : {QPoint(2, 4), QPoint(2, 14), QPoint(16, 9)})
            painter.drawRoundedRect(QRectF(p, QSizeF(6, 6)), 1, 1);
        break;
    case NavRail::Icon::Timeline:
        painter.drawRoundedRect(QRectF(2, 5, 20, 14), 1, 1);
        painter.drawLine(2, 12, 22, 12);
        painter.drawLine(5, 9, 12, 9);
        painter.drawLine(11, 15, 19, 15);
        painter.drawLine(9, 2, 9, 21);
        break;
    case NavRail::Icon::Export:
        painter.drawLine(12, 15, 12, 3);
        painter.drawLine(7, 8, 12, 3);
        painter.drawLine(17, 8, 12, 3);
        painter.drawLine(3, 13, 3, 20);
        painter.drawLine(3, 20, 21, 20);
        painter.drawLine(21, 13, 21, 20);
        break;
    case NavRail::Icon::Collapse:
        for (const int x : {12, 19}) {
            painter.drawLine(x, 5, x - 7, 12);
            painter.drawLine(x - 7, 12, x, 19);
        }
        break;
    }
}

// Always shows the whole name: long ones lose letter spacing, then size.
void drawNavName(QPainter& painter, const QRectF& area, QFont font,
                 const QString& name, qreal spacing)
{
    const qreal plain = QFontMetricsF(font).horizontalAdvance(name);
    spacing = std::clamp((area.width() - plain) / name.size(), 0.0, spacing);
    font.setLetterSpacing(QFont::AbsoluteSpacing, spacing);
    const qreal scale = std::min(1.0, area.width() / (plain + spacing * name.size()));

    painter.save();
    painter.translate(area.center());
    painter.scale(scale, scale);
    painter.setFont(font);
    const QSizeF size = area.size() / scale;
    painter.drawText(QRectF(QPointF(-size.width() / 2, -size.height() / 2), size),
                     Qt::AlignCenter | Qt::TextDontClip, name);
    painter.restore();
}

// Keeps Qt's normal keyboard, accessibility and checked behaviour. Colour and
// height stay the same when the sidebar collapses; only the content changes.
class NavButton final : public QToolButton
{
public:
    NavButton(NavRail* rail, NavRail::Icon icon, const QColor& color)
        : QToolButton(rail), m_rail(rail), m_icon(icon), m_color(color)
    {
        // Maximum: a short window may squeeze the buttons, a tall one must not
        // stretch them.
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Maximum);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
    }

    // Tall enough for "SHOT COMPOSER" to run down a strip with room to spare.
    QSize sizeHint() const override { return {1, 130}; }
    QSize minimumSizeHint() const override { return {1, 60}; }

protected:
    // Outline the focused button only for someone using the keyboard. After a
    // click, or when the window opens, it would look like a second selection.
    void focusInEvent(QFocusEvent* event) override
    {
        const auto reason = event->reason();
        if (reason != Qt::ActiveWindowFocusReason && reason != Qt::PopupFocusReason)
            m_outlined = reason == Qt::TabFocusReason || reason == Qt::BacktabFocusReason;
        QToolButton::focusInEvent(event);
    }

    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        QColor fill = m_color;
        fill.setAlpha(isDown() ? 90 : isChecked() ? 80 : underMouse() ? 55 : 30);
        painter.setPen(hasFocus() && m_outlined ? QPen(m_color, 1) : QPen(Qt::NoPen));
        painter.setBrush(fill);
        painter.drawRoundedRect(QRectF(rect()).adjusted(.5, .5, -.5, -.5), 3, 3);
        if (isChecked())
            painter.fillRect(QRectF(0, 3, 3, height() - 6), m_color);
        if (m_rail->isCollapsed())
            paintStrip(painter);
        else
            paintIcon(painter);
    }

private:
    void paintIcon(QPainter& painter)
    {
        constexpr qreal iconSize = 36;
        constexpr qreal gap = 4;
        constexpr qreal lineHeight = 16;

        QFont font = this->font();
        font.setPixelSize(12);
        font.setWeight(QFont::DemiBold);
        // A name too wide for the button goes on two lines: Shot / Composer.
        QStringList lines{text()};
        if (QFontMetricsF(font).horizontalAdvance(text()) > width() - 16
            && height() >= iconSize + gap + 2 * lineHeight)
            lines = text().split(QLatin1Char(' '));
        const qreal top = (height() - iconSize - gap - lineHeight * lines.size()) / 2;

        painter.save();
        painter.translate((width() - iconSize) / 2, top);
        painter.scale(iconSize / 24, iconSize / 24);
        painter.setPen(QPen(m_color, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.setBrush(Qt::NoBrush);
        drawNavIcon(painter, m_icon);
        painter.restore();

        painter.setPen(m_color);
        QRectF line(3, top + iconSize + gap, width() - 6, lineHeight);
        for (const QString& words : lines) {
            drawNavName(painter, line, font, words, 0);
            line.translate(0, lineHeight);
        }
    }

    // Reads downwards, like the spine of a book.
    void paintStrip(QPainter& painter)
    {
        QFont font = this->font();
        font.setPixelSize(11);
        font.setWeight(QFont::ExtraBold);
        // Rounding letter widths to whole pixels leaves gaps once rotated.
        font.setHintingPreference(QFont::PreferNoHinting);
        painter.setPen(m_color);
        painter.translate(QRectF(rect()).center());
        painter.rotate(90);
        const qreal length = height() * .85;  // keeps the name off both ends
        drawNavName(painter, QRectF(-length / 2, -width() / 2.0, length, width()),
                    font, text().toUpper(), 1.5);
    }

    NavRail*      m_rail;
    NavRail::Icon m_icon;
    QColor        m_color;
    bool          m_outlined{false};
};

} // namespace

NavRail::NavRail(QWidget* parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("MainNavRail"));
    m_layout = new QVBoxLayout(this);
    // One more on the right for the line that paintEvent() draws there.
    m_layout->setContentsMargins(6, 8, 7, 8);
    m_layout->setSpacing(4);
    m_layout->addStretch();

    m_toggle = new NavButton(this, Icon::Collapse, QColor(240, 70, 70));
    // Clicking it must not take the keyboard away from the page.
    m_toggle->setFocusPolicy(Qt::TabFocus);
    connect(m_toggle, &QToolButton::clicked, this,
            [this] { setCollapsed(!m_collapsed); });
    m_layout->addWidget(m_toggle);
    applyState();
}

QToolButton* NavRail::addPage(Icon icon, const QString& name, const QColor& color, int slot)
{
    auto* button = new NavButton(this, icon, color);
    button->setCheckable(true);
    button->setText(name);
    button->setToolTip(name);
    button->setAccessibleName(name);
    button->setFocusPolicy(Qt::StrongFocus);
    m_layout->insertWidget(slot < 0 ? m_pageCount : slot, button);
    ++m_pageCount;
    return button;
}

void NavRail::setCollapsed(bool collapsed)
{
    if (collapsed == m_collapsed) return;
    m_collapsed = collapsed;
    applyState();
}

void NavRail::applyState()
{
    m_toggle->setText(m_collapsed ? tr("Expand") : tr("Collapse"));
    m_toggle->setToolTip(m_collapsed ? tr("Expand sidebar") : tr("Collapse sidebar"));
    m_toggle->setAccessibleName(m_toggle->toolTip());
    setFixedWidth(m_collapsed ? kCollapsedWidth : kOpenWidth);
}

void NavRail::paintEvent(QPaintEvent*)
{
    const auto& colors = WorkspaceTheme::colors(true);
    QPainter painter(this);
    painter.fillRect(rect(), colors.surface0);
    painter.fillRect(width() - 1, 0, 1, height(), colors.separator);
}

} // namespace rt
