/*
 * DockTitleBar.cpp — Custom dock title bar implementation.
 */

#include "widgets/DockTitleBar.h"
#include "Theme.h"
#include "WorkspaceTheme.h"

#include <QContextMenuEvent>
#include <QDockWidget>
#include <QEvent>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QStyle>

namespace rt {

DockTitleBar::DockTitleBar(QDockWidget* dock, const QString& title,
                           QWidget* parent)
    : QWidget(parent ? parent : dock)
    , m_dock(dock)
{
    buildUI();
    setTitle(title);
    applyTheme();

    // A hidden title receives no Show event when its dock leaves a tab
    // group. Follow the owner through splits and saved-layout restores.
    connect(m_dock, &QDockWidget::topLevelChanged,
            this, &DockTitleBar::scheduleVisibilityUpdate);
    connect(m_dock, &QDockWidget::dockLocationChanged,
            this, &DockTitleBar::scheduleVisibilityUpdate);
    connect(m_dock, &QDockWidget::visibilityChanged,
            this, &DockTitleBar::scheduleVisibilityUpdate);
}

void DockTitleBar::buildUI()
{
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(10, 0, 6, 0);
    layout->setSpacing(4);

    // ── Title label ─────────────────────────────────────────────────
    m_titleLabel = new QLabel(this);
    m_titleLabel->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
    m_titleLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_titleLabel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    layout->addWidget(m_titleLabel);

    setFixedHeight(WorkspaceTheme::headerHeight(WorkspaceTheme::enabled(this)));
}

void DockTitleBar::updateTitleLayout()
{
    if (!m_titleLabel) return;
    // No-op: title alignment is set in buildUI/setTitle.
}

void DockTitleBar::resizeEvent(QResizeEvent* event)
{
    static thread_local bool s_inResize = false;
    if (s_inResize) {
        QWidget::resizeEvent(event);
        return;
    }
    s_inResize = true;

    QWidget::resizeEvent(event);

    // A tabbed dock uses QMainWindow's tab bar as its complete header.
    // Do not let resize handling restore height to the zero-height shim.
    if (m_tabbed) {
        s_inResize = false;
        return;
    }

    // For "Audio Meters", dynamically switch between single-line and stacked
    // based on available width to prevent text from being cut off.
    if (m_isAudioMeters && m_titleLabel && !WorkspaceTheme::enabled(this)) {
        QFontMetrics fm(m_titleLabel->font());
        int singleWidth = fm.horizontalAdvance(QStringLiteral("Audio Meters"));
        // Account for layout margins (10 left + 6 right = 16) and some padding
        int available = this->width() - 20;

        bool shouldStack = singleWidth > available;

        if (shouldStack) {
            m_titleLabel->setText(QStringLiteral("Audio\nMeters"));
            m_titleLabel->setAlignment(Qt::AlignCenter);
            setFixedHeight(Theme::metrics().panelHeaderHeight + 14);
        } else {
            m_titleLabel->setText(QStringLiteral("Audio Meters"));
            m_titleLabel->setAlignment(Qt::AlignVCenter | Qt::AlignCenter);
            setFixedHeight(WorkspaceTheme::headerHeight(WorkspaceTheme::enabled(this)));
        }
        updateGeometry();
    }

    s_inResize = false;
}

void DockTitleBar::setTitle(const QString& title)
{
    if (!m_titleLabel) return;

    if (title == QStringLiteral("Audio Meters")) {
        m_isAudioMeters = true;
        m_titleLabel->setText(WorkspaceTheme::enabled(this) ? tr("Audio") : title);
        m_titleLabel->setAlignment(Qt::AlignVCenter | Qt::AlignCenter);
        setFixedHeight(m_tabbed ? 0 : WorkspaceTheme::headerHeight(WorkspaceTheme::enabled(this)));
        // resizeEvent will handle switching to stacked if needed
    } else {
        m_isAudioMeters = false;
        m_titleLabel->setText(title);
        m_titleLabel->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
        setFixedHeight(m_tabbed ? 0 : WorkspaceTheme::headerHeight(WorkspaceTheme::enabled(this)));
    }
}

QSize DockTitleBar::sizeHint() const
{
    if (m_tabbed)
        return {0, 0};
    return {200, WorkspaceTheme::headerHeight(WorkspaceTheme::enabled(this))};
}

QSize DockTitleBar::minimumSizeHint() const
{
    if (m_tabbed)
        return {0, 0};
    // For "Audio Meters", ensure minimum width accommodates stacked text
    if (m_isAudioMeters && m_titleLabel) {
        QFontMetrics fm(m_titleLabel->font());
        int stackedWidth = qMax(fm.horizontalAdvance(QStringLiteral("Audio")),
                                 fm.horizontalAdvance(QStringLiteral("Meters")));
        // Account for layout margins (10 left + 6 right = 16) and some padding
        return {stackedWidth + 24, WorkspaceTheme::headerHeight(WorkspaceTheme::enabled(this))};
    }
    return {10, WorkspaceTheme::headerHeight(WorkspaceTheme::enabled(this))};
}

void DockTitleBar::applyTheme()
{
    const bool dark = WorkspaceTheme::enabled(this);
    const auto& tc = WorkspaceTheme::colors(dark);
    const auto& ty = Theme::typography();

    const QString style =
        QStringLiteral("QLabel { color: %1; font-size: %2px; font-weight: %4;"
                        " letter-spacing: %3px; background: transparent; }")
            .arg(Theme::rgb(dark ? tc.textBright : tc.dockTitleText))
            .arg(dark ? 12 : ty.sizeCaption)
            .arg(dark ? 0.0 : 0.5)
            .arg(dark ? 400 : 600);
    int header = WorkspaceTheme::headerHeight(dark);
    if (m_isAudioMeters) {
        const bool stacked = !dark && QFontMetrics(m_titleLabel->font())
            .horizontalAdvance(QStringLiteral("Audio Meters")) > width() - 20;
        m_titleLabel->setText(dark ? tr("Audio") : stacked
            ? QStringLiteral("Audio\nMeters") : QStringLiteral("Audio Meters"));
        if (stacked) header += 14;
    }
    setFixedHeight(m_tabbed ? 0 : header);
    if (m_titleLabel->styleSheet() != style)
        m_titleLabel->setStyleSheet(style);
}

void DockTitleBar::paintEvent(QPaintEvent* event)
{
    static thread_local int s_paintDepth = 0;
    if (++s_paintDepth > 5) {
        --s_paintDepth;
        QWidget::paintEvent(event);
        return;
    }
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, false);
    const bool dark = WorkspaceTheme::enabled(this);
    const auto& tc = WorkspaceTheme::colors(dark);

    p.fillRect(rect(), tc.dockTitleBg);

    // Bottom separator
    if (!dark) {
        p.setPen(tc.border);
        p.drawLine(0, height() - 1, width(), height() - 1);
    }

    // In Dual Monitors the selected tab has its own underline. The
    // workspace draws keyboard focus separately around the whole panel.
    const bool focused = m_dock && m_dock->property("panelFocused").toBool();
    if (dark) {
        const int tabWidth = m_isAudioMeters ? width()
            : qMin(width(), m_titleLabel->sizeHint().width() + 20);
        const bool fits = width() >= tabWidth + 12;
        if (fits && m_dock->features().testFlag(QDockWidget::DockWidgetMovable)) {
            for (int row = -1; row <= 1; ++row)
                p.fillRect(tabWidth - 1, height() / 2 + row * 3, 8, 1, tc.textSecondary);
        }
        if (focused && width() > 16) {
            const int underline = fits ? tabWidth : tabWidth - 14;
            p.fillRect(8, height() - 1, qMin(width() - 16, underline), 1, tc.textPrimary);
        }
    } else if (focused) {
        p.fillRect(0, height() - 2, width(), 2, tc.accent);
    }

    --s_paintDepth;
}

void DockTitleBar::mouseDoubleClickEvent(QMouseEvent* event)
{
    // Only toggle floating when double-clicking the title label
    if (m_dock && event->button() == Qt::LeftButton &&
        m_titleLabel && m_titleLabel->geometry().contains(event->pos())) {
        m_dock->setFloating(!m_dock->isFloating());
    }
}

void DockTitleBar::mousePressEvent(QMouseEvent* event)
{
    // Only allow drag-to-move when grabbing the title label (Premiere Pro
    // behavior).  Clicks elsewhere on the title bar are consumed so
    // QDockWidget never starts its internal drag handler.
    if (m_titleLabel && m_titleLabel->geometry().contains(event->pos())) {
        event->ignore();  // propagate to QDockWidget → drag
    } else {
        event->accept();  // consume → no drag
    }
}

void DockTitleBar::mouseMoveEvent(QMouseEvent* event)
{
    event->ignore();
}

void DockTitleBar::mouseReleaseEvent(QMouseEvent* event)
{
    event->ignore();
}

void DockTitleBar::contextMenuEvent(QContextMenuEvent* event)
{
    if (!m_dock) return;
    QMenu menu(this);
    bool floating = m_dock->isFloating();
    menu.addAction(floating ? tr("Dock Panel") : tr("Float Panel"), [this]() {
        m_dock->setFloating(!m_dock->isFloating());
    });
    menu.addAction(tr("Close Panel"), [this]() {
        m_dock->close();
    });
    menu.exec(event->globalPos());
}

bool DockTitleBar::event(QEvent* event)
{
    if (event->type() == QEvent::StyleChange && m_titleLabel)
        applyTheme();
    if (event->type() == QEvent::Show ||
        event->type() == QEvent::ParentChange ||
        event->type() == QEvent::LayoutRequest) {
        scheduleVisibilityUpdate();
    }
    return QWidget::event(event);
}

void DockTitleBar::scheduleVisibilityUpdate()
{
    if (m_visibilityQueued) return;
    m_visibilityQueued = true;
    QMetaObject::invokeMethod(this, [this] {
        m_visibilityQueued = false;
        updateVisibility();
    }, Qt::QueuedConnection);
}

bool DockTitleBar::isTabbed() const
{
    if (!m_dock || m_dock->isFloating()) return false;
    auto* mainWin = qobject_cast<QMainWindow*>(m_dock->parentWidget());
    if (!mainWin) return false;
    // Qt can retain old tab bars across a layout switch. A matching text
    // there (or on a sequence tab) says nothing about this dock's group.
    for (auto* peer : mainWin->tabifiedDockWidgets(m_dock))
        if (peer != m_dock && !peer->isHidden() && !peer->isFloating())
            return true;
    return false;
}

void DockTitleBar::updateVisibility()
{
    // Re-entrancy guard: prevent infinite recursion if updateGeometry()
    // triggered from within this function causes another layout pass that
    // re-emits LayoutRequest/Show events back to this title bar.
    if (m_updatingVisibility) {
        spdlog::trace("DockTitleBar::updateVisibility: re-entrancy detected, skipping");
        return;
    }
    const bool tabbed = isTabbed();
    if (m_tabbed == tabbed && isHidden() == tabbed) return;
    m_updatingVisibility = true;
    m_tabbed = tabbed;
    // Qt still reserves a custom title bar's size hint when it is merely
    // hidden. Collapse it to a true zero-height shim so tab content starts
    // directly under the QMainWindow tab row.
    if (m_tabbed) {
        setFixedHeight(0);
        setVisible(false);
    } else {
        setVisible(true);
        setFixedHeight(WorkspaceTheme::headerHeight(WorkspaceTheme::enabled(this)));
    }
    updateGeometry();

    m_updatingVisibility = false;
}

} // namespace rt
