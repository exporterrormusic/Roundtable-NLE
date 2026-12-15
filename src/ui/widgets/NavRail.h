/*
 * NavRail.h — The sidebar that switches between the main pages.
 *
 * Open, each page is an icon with its name underneath. Collapsed, each is a
 * narrow strip in the page's own colour with the name running down it.
 */

#pragma once

#include <QWidget>

class QColor;
class QToolButton;
class QVBoxLayout;

namespace rt {

class NavRail final : public QWidget
{
    Q_OBJECT

public:
    enum class Icon
    {
        Projects, Characters, ShotComposer, ScriptSync, ComfyUI, Timeline, Export,
        Collapse
    };

    static constexpr int kOpenWidth = 100;
    static constexpr int kCollapsedWidth = 44;

    explicit NavRail(QWidget* parent = nullptr);

    /// Add a page button. `slot` counts down from the top; the default adds it
    /// below the pages already there.
    QToolButton* addPage(Icon icon, const QString& name, const QColor& strip,
                         int slot = -1);

    [[nodiscard]] bool isCollapsed() const noexcept { return m_collapsed; }
    void setCollapsed(bool collapsed);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    void applyState();

    QVBoxLayout* m_layout{nullptr};
    QToolButton* m_toggle{nullptr};
    int          m_pageCount{0};
    bool         m_collapsed{false};
};

} // namespace rt
