#pragma once

#include "Theme.h"

#include <QTabBar>
#include <QTabWidget>
#include <QVariant>
#include <QWidget>

#include <algorithm>

namespace rt {

// Opt-in chrome for one timeline workspace. The application stylesheet,
// preferences and standard layout stay intact when switching back.
class WorkspaceTheme final
{
public:
    [[nodiscard]] static const ThemeColors& colors(bool dark)
    {
        if (dark) return dualPalette();
        return Theme::colors();
    }

    [[nodiscard]] static QColor railBackground(bool dark)
    {
        if (dark) return colors(true).surface0;
        const auto& bg = Theme::colors().surface0;
        return QColor(std::max(0, bg.red() - 4), std::max(0, bg.green() - 4),
                      std::max(0, bg.blue() - 4));
    }

    [[nodiscard]] static bool enabled(const QWidget* widget)
    {
        for (auto* w = widget; w; w = w->parentWidget()) {
            if (w->property("rtDarkerWorkspace").toBool()) return true;
        }
        return false;
    }

    [[nodiscard]] static int headerHeight(bool dark)
    {
        return dark ? 25 : Theme::metrics().panelHeaderHeight;
    }

    // Qt reuses dock tabs and also creates new ones while restoring layouts.
    // Preserve the native base line setting on each bar, including floating groups.
    static void styleDockTabs(QTabBar* bar, bool dark)
    {
        bar->setFixedHeight(headerHeight(dark));
        constexpr auto key = "_rtDockDrawBase";
        if (dark) {
            if (!bar->property(key).isValid()) bar->setProperty(key, bar->drawBase());
            bar->setDrawBase(false);
        } else if (const auto previous = bar->property(key); previous.isValid()) {
            bar->setDrawBase(previous.toBool());
            bar->setProperty(key, QVariant());
        }
    }

    static void apply(QWidget* workspace, bool dark)
    {
        if (!workspace || workspace->property("rtDarkerWorkspace").toBool() == dark)
            return;

        // A panel can request styles before Theme::apply() installs the preset.
        // Inherit the live clip and status colors once on entry, outside paint.
        if (dark) dualPalette() = makeDualPalette();
        workspace->setProperty("rtDarkerWorkspace", dark ? QVariant(true) : QVariant());
        if (dark) {
            if (workspace->testAttribute(Qt::WA_SetPalette))
                workspace->setProperty("_rtPreviousPalette", workspace->palette());
            auto palette = workspace->palette();
            const auto& c = colors(true);
            for (auto group : {QPalette::Active, QPalette::Inactive}) {
                palette.setColor(group, QPalette::Window, c.window);
                palette.setColor(group, QPalette::WindowText, c.text);
                palette.setColor(group, QPalette::Base, c.base);
                palette.setColor(group, QPalette::AlternateBase, c.alternateBase);
                palette.setColor(group, QPalette::Button, c.button);
                palette.setColor(group, QPalette::ButtonText, c.buttonText);
                palette.setColor(group, QPalette::Text, c.text);
                palette.setColor(group, QPalette::Highlight, c.highlight);
                palette.setColor(group, QPalette::HighlightedText, c.highlightedText);
                palette.setColor(group, QPalette::Link, c.accent);
            }
            workspace->setPalette(palette);
        }
        toggleRules(workspace, dark, workspaceRules());
        if (!dark) {
            // A default palette restores inheritance when there was no override.
            workspace->setPalette(workspace->property("_rtPreviousPalette").value<QPalette>());
            workspace->setProperty("_rtPreviousPalette", QVariant());
        }

        // Sequence, bin and library bars have local rules with priority over
        // inherited QSS. Keep their own padding, close buttons and drag targets.
        for (auto* bar : workspace->findChildren<QTabBar*>()) {
            if (bar->property("roundtableDockTabBar").toBool()) {
                styleDockTabs(bar, dark);
                continue;
            }
            auto* tabs = qobject_cast<QTabWidget*>(bar->parentWidget());
            if (!bar->styleSheet().isEmpty() || (tabs && !tabs->styleSheet().isEmpty()))
                toggleRules(bar, dark, localTabRules());
        }
    }

    // Effect controls create their own locally styled values on selection.
    // Match by ancestor so a value made in either mode survives a later switch.
    [[nodiscard]] static const QString& scrubbyRules()
    {
        const auto& c = colors(true);
        static const QString rules = QStringLiteral(
            "QWidget[rtDarkerWorkspace=\"true\"] QDoubleSpinBox:enabled {"
            " color: %1; background: transparent; border: 1px solid transparent; border-radius: 2px;"
            " font-size: 11px; font-weight: 400; padding: 0 1px; }"
            "QWidget[rtDarkerWorkspace=\"true\"] QDoubleSpinBox:enabled:hover { background: %3; }"
            "QWidget[rtDarkerWorkspace=\"true\"] QDoubleSpinBox:enabled:focus { background: %2; color: white; border-color: %4; }")
            .arg(c.accent.name(), c.inputBg.name(), c.border.name(), c.inputBorderFocus.name());
        return rules;
    }

    // Append local rules only while active. Existing widget-specific sheets
    // have higher precedence than the sheet inherited from the workspace.
    static void toggleRules(QWidget* widget, bool dark, const QString& rules)
    {
        QString sheet = widget->styleSheet();
        if (sheet.endsWith(rules) == dark) return;
        if (dark) sheet += rules;
        else sheet.chop(rules.size());
        widget->setStyleSheet(sheet);
    }

private:
    [[nodiscard]] static ThemeColors makeDualPalette()
    {
        ThemeColors c = Theme::colors();
        c.surface0 = c.window = c.panel = c.panelContentBg = QColor::fromRgb(0x1e1e1e);
        c.surface1 = c.dockTitleBg = c.panelHeaderBg = c.alternateBase = c.surface0;
        c.surface2 = c.controlBg = c.button = QColor::fromRgb(0x303030);
        c.surface3 = c.controlBgHover = c.buttonHover = QColor::fromRgb(0x343434);
        c.border = c.inputBorder = c.panelBorder = c.controlBorder = c.surface3;
        c.separator = QColor::fromRgb(0x070707);
        c.inputBg = c.base = QColor::fromRgb(0x0e0e0e);
        c.text = c.textPrimary = c.buttonText = QColor::fromRgb(0xc9c9c9);
        c.textDim = c.textSecondary = c.dockTitleText = QColor::fromRgb(0xb4b4b4);
        c.textBright = c.highlightedText = QColor::fromRgb(0xe0e0e0);
        c.accent = QColor::fromRgb(0x249aff);
        c.dockTitleActive = c.controlBorderFocus = c.inputBorderFocus = QColor::fromRgb(0x248ae9);
        c.highlight = c.inputSelection = c.accentSubtle = QColor::fromRgb(0x3d3d3d);
        return c;
    }

    [[nodiscard]] static ThemeColors& dualPalette()
    {
        static ThemeColors palette = makeDualPalette();
        return palette;
    }

    [[nodiscard]] static const QString& workspaceRules()
    {
        const auto& c = colors(true);
        static const QString rules = QStringLiteral(R"(
QWidget[rtDarkerWorkspace="true"] { font: 12px "Segoe UI"; }
QWidget[rtDarkerWorkspace="true"], QMainWindow, QDockWidget, QTabWidget::pane {
    background: %1; border-color: %4;
}
QMainWindow::separator { background: %5; width: 3px; height: 3px; }
QSplitter::handle { background: %5; }
QSplitter::handle:horizontal { width: 3px; }
QSplitter::handle:vertical { height: 3px; }
QMainWindow::separator:hover, QSplitter::handle:hover { background: %9; }
QTabBar, QTabBar::tab { background: %2; color: %7; }
QTabBar::tab:hover:!selected { background: %4; color: %6; }
QTabBar::tab:selected { background: %2; color: %8; border-bottom-color: #cecece; }
QTabBar[roundtableDockTabBar="true"] { background: %2; border: none; }
QTabBar[roundtableDockTabBar="true"]::tab {
    background: %2; padding: 0 10px; margin: 0 2px 0 0;
    border: none; border-bottom: 1px solid transparent; color: %7;
    min-height: 24px; max-height: 24px; font-size: 12px; font-weight: 400;
}
QTabBar[roundtableDockTabBar="true"]::tab:selected,
QTabBar[roundtableDockTabBar="true"][panelBarActive="true"]::tab:selected {
    background: %2; color: %8; font-weight: 400; border-bottom: 1px solid #cecece;
}
QTabBar[roundtableDockTabBar="true"]::tab:hover:!selected { background: %4; color: %6; }
QTabBar::scroller { width: 32px; }
QTabBar QToolButton { background: %2; color: %7; border: none; padding: 0; }
QTabBar QToolButton:hover { background: %4; color: %8; }
QListView, QTreeView, QTableView {
    background: %1; alternate-background-color: %2; border-color: %4;
    selection-background-color: %10; selection-color: %8;
}
QListView::item:selected, QTreeView::item:selected, QTableView::item:selected {
    background: %10; color: %8;
}
QHeaderView::section { background: %2; color: %7; border-color: %4; }
QLineEdit:enabled, QSpinBox:enabled, QDoubleSpinBox:enabled {
    background: %11; color: %6; border-color: %4; selection-background-color: %10;
}
QComboBox:enabled { background: %3; color: %6; border-color: %4; }
QLineEdit:focus, QSpinBox:focus, QDoubleSpinBox:focus, QComboBox:focus { border-color: %9; }
)").arg(c.surface0.name(), c.surface1.name(), c.surface2.name(), c.border.name(),
        c.separator.name(), c.text.name(), c.textSecondary.name(), c.textBright.name(),
        c.dockTitleActive.name()).arg(c.highlight.name(), c.inputBg.name());
        return rules;
    }

    [[nodiscard]] static const QString& localTabRules()
    {
        const auto& c = colors(true);
        // These local sheets remove the tab border. Draw the underline inside
        // the existing 24–28px tab, without adding to its size hint.
        static const QString rules = QStringLiteral(R"(
QTabBar { background: %1; border-color: %2; }
QTabBar::tab { background: %1; color: %3; border-right-color: transparent; font-size: 12px; }
QTabBar::tab:hover:!selected { background: %2; color: %4; }
QTabBar::tab:selected {
    color: %4; font-weight: 400;
    background: qlineargradient(x1:0, y1:0, x2:0, y2:1,
        stop:0 %5, stop:0.959 %5, stop:0.96 %6, stop:1 %6);
}
)").arg(c.dockTitleBg.name(), c.border.name(), c.textSecondary.name(), c.textPrimary.name(),
        c.surface1.name(), QStringLiteral("#cecece"));
        return rules;
    }
};

} // namespace rt
