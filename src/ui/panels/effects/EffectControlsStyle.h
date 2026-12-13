#pragma once

#include "WorkspaceTheme.h"

namespace rt::effectStyle {

// The tree is built on selection and can survive several workspace changes.
// Store both fixed heights on the widget so changing the theme doesn't
// require rebuilding the tree (which would discard the active edit).
inline void setHeight(QWidget* widget, int standard, int compact = 23)
{
    widget->setProperty("rtInspectorHeights", QSize(standard, compact));
    widget->setFixedHeight(WorkspaceTheme::enabled(widget) ? compact : standard);
}

inline void refreshHeights(QWidget* inspector, bool compact)
{
    for (auto* widget : inspector->findChildren<QWidget*>()) {
        const QVariant value = widget->property("rtInspectorHeights");
        if (!value.isValid()) continue;
        const auto heights = value.toSize();
        widget->setFixedHeight(compact ? heights.height() : heights.width());
    }
}

// The inspector creates rows on demand and several controls have local QSS.
// Keep their normal rules and let the workspace ancestor select the overrides.
inline QString scoped(const QString& selector, const QString& declarations)
{
    return QStringLiteral("\nQWidget[rtDarkerWorkspace=\"true\"] %1 { %2 }")
        .arg(selector, declarations);
}

inline QString header(bool selected = false, bool subsection = false)
{
    const auto& c = Theme::colors();
    const auto& dark = WorkspaceTheme::colors(true);
    return QStringLiteral("QWidget { background: %1; border-bottom: 1px solid %2; %3 }")
        .arg((selected ? c.accentDim : c.surface2).name(), c.border.name(),
             subsection ? QStringLiteral("border-top: 1px solid %1;").arg(c.border.name()) : QString())
        + scoped(QStringLiteral("QWidget"),
                 QStringLiteral("background: %1; border-color: #101010;")
                    .arg((selected ? dark.highlight : dark.surface0).name()));
}

inline QString sectionTitle(bool active = true)
{
    const auto& dark = WorkspaceTheme::colors(true);
    return QStringLiteral("QLabel { color: %1; font-size: %2px; font-weight: bold; background: transparent; }")
        .arg((active ? Theme::colors().textPrimary : Theme::colors().textTertiary).name())
        .arg(Theme::typography().sizeXs)
        + scoped(QStringLiteral("QLabel"),
                 QStringLiteral("color: %1; font-size: 12px; font-weight: 400; border: none;")
                     .arg(active ? QStringLiteral("#c5c5c5") : dark.textSecondary.name()));
}

inline QString sectionArrow()
{
    const auto& tc = Theme::colors();
    const auto& dark = WorkspaceTheme::colors(true);
    return QStringLiteral(
        "QToolButton { color: %1; font-size: %3px; background: transparent; border: none; padding: 0; }"
        "QToolButton:hover { color: %2; }")
        .arg(tc.textTertiary.name(), tc.textPrimary.name()).arg(Theme::typography().sizeXxs)
        + scoped(QStringLiteral("QToolButton:!hover"),
                 QStringLiteral("color: %1;").arg(dark.textSecondary.name()));
}

inline QString category()
{
    const auto& c = Theme::colors();
    return QStringLiteral("QLabel { background: %1; color: %2; font-size: %4px; padding-left: 8px; "
                          "border-bottom: 1px solid %3; }")
        .arg(c.surface3.name(), c.textSecondary.name(), c.border.name())
        .arg(Theme::typography().sizeXxs)
        + scoped(QStringLiteral("QLabel"),
                 QStringLiteral("background: #1e1e1e; color: #a4a4a4; font-size: 11px; border-color: #313131;"));
}

} // namespace rt::effectStyle
