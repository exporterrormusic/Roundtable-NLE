/*
 * TimelineWorkspacePanelsCentral.cpp — the inner main window's central
 * widget: sequence tab bar, timeline toolbar and timeline panel, plus the
 * tool column (its own "Tools" dock). Part of createPanelWidgets().
 */

#include "panels/timeline/TimelineWorkspace.h"

#include "CompositeService.h"
#include "Theme.h"
#include "WorkspaceTheme.h"
#include "command/CommandStack.h"
#include "command/commands/MarkerCommands.h"
#include "panels/monitors/ProgramMonitor.h"
#include "panels/timeline/SequenceTabsController.h"
#include "panels/timeline/TimelinePanel.h"
#include "playback/PlaybackController.h"
#include "spine/AnimationVideoCache.h"
#include "timeline/EditOperations.h"
#include "timeline/Timeline.h"
#include "widgets/ToolButton.h"
#include "widgets/ToolGroupButton.h"
#include "widgets/VUMeter.h"

#include <QAction>
#include <QDockWidget>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSlider>
#include <QToolButton>
#include <QVBoxLayout>

#include <memory>

namespace rt {

namespace {

// The standard toolbar uses the original text and platform glyphs. In the
// optional layout, paint consistent outline icons at the widget's device scale.
class TimelineToolbarButton final : public QToolButton
{
public:
    enum Glyph { Nest, Snap, Link, Marker, Captions };
    explicit TimelineToolbarButton(Glyph glyph) : m_glyph(glyph) {}

protected:
    void paintEvent(QPaintEvent* event) override
    {
        if (!WorkspaceTheme::enabled(this)) {
            QToolButton::paintEvent(event);
            return;
        }
        const auto& c = WorkspaceTheme::colors(true);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        if (!isEnabled()) p.setOpacity(0.45);
        p.setPen(hasFocus() ? QPen(c.dockTitleActive) : QPen(Qt::NoPen));
        p.setBrush(isDown() ? c.border : isChecked() ? c.highlight :
                   underMouse() ? c.surface2 : QColor(Qt::transparent));
        p.drawRoundedRect(rect().adjusted(1, 1, -1, -1), 3, 3);
        p.translate(QRectF(rect()).center());
        const auto ink = isChecked() ? QColor::fromRgb(0xdedede)
                       : underMouse() ? c.textBright : QColor::fromRgb(0xb0b0b0);
        p.setPen(QPen(ink, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(Qt::NoBrush);
        switch (m_glyph) {
        case Nest: {
            QPainterPath back;
            back.moveTo(-3, -3);
            back.lineTo(-3, -6);
            back.lineTo(6, -6);
            back.lineTo(6, 3);
            back.lineTo(3, 3);
            p.drawPath(back);
            p.drawRect(QRectF(-6, -3, 9, 9));
            break;
        }
        case Snap: {
            p.setPen(QPen(ink, 3.5));
            QPainterPath magnet;
            magnet.moveTo(-5, 4);
            magnet.lineTo(-5, -1);
            magnet.cubicTo(-5, -8, 5, -8, 5, -1);
            magnet.lineTo(5, 4);
            p.drawPath(magnet);
            p.setPen(QPen(ink, 3.5));
            p.drawLine(QPointF(-5, 4), QPointF(-5, 6));
            p.drawLine(QPointF(5, 4), QPointF(5, 6));
            break;
        }
        case Link:
            p.rotate(-45);
            p.drawRoundedRect(QRectF(-8, -3, 9, 6), 3, 3);
            p.drawRoundedRect(QRectF(-1, -3, 9, 6), 3, 3);
            p.drawLine(QPointF(-3, 0), QPointF(3, 0));
            break;
        case Marker:
            p.drawPolygon(QPolygonF{{-4, -6}, {4, -6}, {4, 2}, {0, 7}, {-4, 2}});
            break;
        case Captions: {
            QFont caption(QStringLiteral("Segoe UI"));
            caption.setPixelSize(12);
            caption.setWeight(QFont::Bold);
            p.setFont(caption);
            p.drawText(QRect(-13, -10, 26, 20), Qt::AlignCenter, text());
            break;
        }
        }
    }

private:
    Glyph m_glyph;
};

void setTimelineStyle(QWidget* widget, bool dual, const QString& rules)
{
    constexpr auto previous = "_rtTimelineStandardStyle";
    const auto saved = widget->property(previous);
    if (dual) {
        if (!saved.isValid()) widget->setProperty(previous, widget->styleSheet());
        widget->setStyleSheet(rules);
    } else if (saved.isValid()) {
        widget->setStyleSheet(saved.toString());
        widget->setProperty(previous, QVariant());
    }
}

} // namespace

void TimelineWorkspace::refreshTimelineAppearance()
{
    if (!m_timelineTimecode || !m_timelinePanel) return;
    const bool dual = WorkspaceTheme::enabled(this);
    auto* toolbar = m_timelineTimecode->parentWidget();
    toolbar->setFixedHeight(dual ? 34 : 30);
    toolbar->layout()->setContentsMargins(dual ? 10 : 6, 0, dual ? 10 : 6, 0);
    setTimelineStyle(toolbar, dual, QStringLiteral(
        "QWidget#timelineToolbar { background: #1e1e1e; border-bottom: 1px solid #303030; }"));
    m_timelineTimecode->setFixedSize(dual ? QSize(140, 26) : QSize(100, 22));
    m_timelineTimecode->setAlignment(dual ? Qt::AlignLeft | Qt::AlignVCenter : Qt::AlignCenter);
    setTimelineStyle(m_timelineTimecode, dual, QStringLiteral(
        "QLabel { font-family: 'Consolas', monospace; font-size: 16px; font-weight: 400;"
        " color: #52a8ff; background: transparent; border: none; padding: 0; }"));
    for (auto* button : toolbar->findChildren<QToolButton*>()) button->update();
    if (auto* tools = dockForPanel(QStringLiteral("Tools"))) {
        auto* column = tools->widget();
        setTimelineStyle(column, dual, QStringLiteral("QWidget { background: #1e1e1e; }"));
        // Nine 32px tools + 4px inset + the title fit in a 320px dock.
        // Collapse the fixed spacers on either side of each separator,
        // preserving the expanding stretch below the mask tool group.
        auto* layout = column->layout();
        layout->setContentsMargins(4, dual ? 4 : 6, 4, 0);
        for (int i = 0; i < layout->count(); ++i) {
            auto* gap = layout->itemAt(i)->spacerItem();
            if (gap && gap->sizePolicy().verticalPolicy() == QSizePolicy::Fixed)
                gap->changeSize(0, dual ? 0 : 3, QSizePolicy::Minimum, QSizePolicy::Fixed);
        }
        for (auto* separator : column->findChildren<QFrame*>(QString(), Qt::FindDirectChildrenOnly))
            separator->setVisible(!dual);
        for (auto* button : m_toolButtons) {
            if (!button) continue;
            button->setFixedHeight(dual ? 32 : 34);
            button->update();
        }
        layout->invalidate();
        column->updateGeometry();
        tools->updateGeometry();
    }
    m_timelinePanel->refreshTimelineAppearance();
    if (m_timelineVUMeter) m_timelineVUMeter->update();
}

void TimelineWorkspace::createCentralWidget()
{
    auto* centralContainer = new QWidget;
    centralContainer->setMinimumHeight(200);
    auto* centralLayout = new QHBoxLayout(centralContainer);
    centralLayout->setContentsMargins(0, 0, 0, 0);
    centralLayout->setSpacing(0);

    QWidget* toolColumn = createToolColumn();

    // -- Center: Toolbar + Timeline Panel ---------------------------------
    auto* centerContainer = new QWidget;
    auto* centerLayout = new QVBoxLayout(centerContainer);
    centerLayout->setContentsMargins(0, 0, 0, 0);
    centerLayout->setSpacing(0);

    // -- Sequence tab bar row ---------------------------------------------
    centerLayout->addWidget(m_sequenceTabs->createTabBar());

    // -- Timeline toolbar row ---------------------------------------------
    centerLayout->addWidget(createTimelineToolbar());

    // -- Timeline Panel ----------------------------------------------------
    m_timelinePanel = new TimelinePanel(this);
    if (m_timeline) m_timelinePanel->setTimeline(m_timeline);
    if (m_compositeService) m_timelinePanel->setCompositeService(m_compositeService.get());
    if (m_commandStack) m_timelinePanel->setCommandStack(m_commandStack);
    if (m_shortcutManager) m_timelinePanel->setShortcutManager(m_shortcutManager);
    if (m_mediaPool) m_timelinePanel->setMediaPool(m_mediaPool);
    connect(m_timelinePanel, &TimelinePanel::mediaRelinkRequested,
            this, &TimelineWorkspace::relinkMedia);
#ifdef ROUNDTABLE_HAS_SPINE
    if (m_compositeService && m_compositeService->animVideoCache())
        m_timelinePanel->setAnimVideoCache(m_compositeService->animVideoCache());
#endif
    centerLayout->addWidget(m_timelinePanel, 1);
    // The Snap button shows snapping however it was switched.
    connect(m_timelinePanel, &TimelinePanel::snappingChanged,
            m_snapButton, [button = m_snapButton](bool enabled) {
        const QSignalBlocker block(button);
        button->setChecked(enabled);
    });

    centralLayout->addWidget(centerContainer);

    // Wrap tool column in its own dock widget
    makeDock("Tools", toolColumn, /*closable=*/false);

    m_innerMainWindow->setCentralWidget(centralContainer);
}

QWidget* TimelineWorkspace::createToolColumn()
{
    const auto& tc = Theme::colors();

    // -- Left: Vertical Tool Column (Premiere Pro style) ------------------
    auto* toolColumn = new QWidget;
    toolColumn->setMinimumWidth(48);
    toolColumn->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
    toolColumn->setStyleSheet(QStringLiteral(
        "QWidget { background: %1; }")
        .arg(Theme::hex(tc.surface0)));
    auto* toolColumnLayout = new QVBoxLayout(toolColumn);
    toolColumnLayout->setContentsMargins(4, 6, 4, 0);
    toolColumnLayout->setSpacing(0);
    toolColumnLayout->setAlignment(Qt::AlignHCenter | Qt::AlignTop);

    auto* btnSelection = new ToolButton(ToolButton::Selection);
    btnSelection->setFixedSize(40, 34);
    btnSelection->setToolTip(QStringLiteral("Selection Tool (A)"));
    btnSelection->setChecked(true);

    auto* btnRazor = new ToolButton(ToolButton::Razor);
    btnRazor->setFixedSize(40, 34);
    btnRazor->setToolTip(QStringLiteral("Razor Tool (B)"));

    auto* btnRipple = new ToolButton(ToolButton::Ripple);
    btnRipple->setFixedSize(40, 34);
    btnRipple->setToolTip(QStringLiteral("Ripple Edit Tool (N)"));

    auto* btnRolling = new ToolButton(ToolButton::Rolling);
    btnRolling->setFixedSize(40, 34);
    btnRolling->setToolTip(QStringLiteral("Rolling Edit Tool (R)"));

    auto* btnSlip = new ToolButton(ToolButton::Slip);
    btnSlip->setFixedSize(40, 34);
    btnSlip->setToolTip(QStringLiteral("Slip Tool (S)"));

    auto* btnSlide = new ToolButton(ToolButton::Slide);
    btnSlide->setFixedSize(40, 34);
    btnSlide->setToolTip(QStringLiteral("Slide Tool (U)"));

    auto* btnText = new ToolButton(ToolButton::Text);
    btnText->setFixedSize(40, 34);
    btnText->setToolTip(QStringLiteral("Text Tool (T)"));

    auto* btnZoom = new ToolButton(ToolButton::Zoom);
    btnZoom->setFixedSize(40, 34);
    btnZoom->setToolTip(QStringLiteral("Zoom Tool (Z) — Click: Zoom In, Alt+Click: Zoom Out"));

    // Pen / Ellipse / Rectangle Mask share one slot, as in Premiere: click
    // uses the last-picked tool, press-and-hold or right-click picks another.
    auto* btnMaskTools = new ToolGroupButton({
        {ToolButton::PenMask, QStringLiteral("Pen Mask Tool (P)"),
         static_cast<int>(EditTool::PenMask)},
        {ToolButton::EllipseMask,
         QStringLiteral("Ellipse Mask Tool (Shift: circle, Alt: from center)"),
         static_cast<int>(EditTool::EllipseMask)},
        {ToolButton::RectangleMask,
         QStringLiteral("Rectangle Mask Tool (Shift: square, Alt: from center)"),
         static_cast<int>(EditTool::RectangleMask)},
    });
    btnMaskTools->setObjectName(QStringLiteral("penMaskToolButton"));
    btnMaskTools->setFixedSize(40, 34);

    auto addToolSep = [&]() {
        auto* sep = new QFrame;
        sep->setFrameShape(QFrame::HLine);
        sep->setFrameShadow(QFrame::Plain);
        sep->setFixedHeight(1);
        sep->setStyleSheet(QStringLiteral(
            "QFrame { color: %1; }")
            .arg(Theme::hex(tc.border)));
        toolColumnLayout->addSpacing(3);
        toolColumnLayout->addWidget(sep);
        toolColumnLayout->addSpacing(3);
    };

    toolColumnLayout->addWidget(btnSelection);
    addToolSep();
    toolColumnLayout->addWidget(btnRazor);
    addToolSep();
    toolColumnLayout->addWidget(btnRipple);
    addToolSep();
    toolColumnLayout->addWidget(btnRolling);
    addToolSep();
    toolColumnLayout->addWidget(btnSlip);
    addToolSep();
    toolColumnLayout->addWidget(btnSlide);
    addToolSep();
    toolColumnLayout->addWidget(btnText);
    addToolSep();
    toolColumnLayout->addWidget(btnZoom);
    addToolSep();
    toolColumnLayout->addWidget(btnMaskTools);
    toolColumnLayout->addStretch();

    // Store tool buttons for sync with shortcuts
    m_toolButtons[0] = btnSelection;
    m_toolButtons[1] = btnRipple;
    m_toolButtons[2] = btnRolling;
    m_toolButtons[3] = btnRazor;
    m_toolButtons[4] = btnSlip;
    m_toolButtons[5] = btnSlide;
    m_toolButtons[6] = btnText;
    m_toolButtons[7] = btnZoom;
    m_toolButtons[8] = btnMaskTools;

    return toolColumn;
}

QWidget* TimelineWorkspace::createTimelineToolbar()
{
    const auto& tc = Theme::colors();

    auto* toolbar = new QWidget;
    toolbar->setFixedHeight(30);
    toolbar->setStyleSheet(QStringLiteral(
        "QWidget#timelineToolbar { background: %1; border-top: 1px solid %2; "
        "border-bottom: 1px solid %3; }")
        .arg(Theme::hex(tc.surface2))
        .arg(Theme::hex(tc.surface3))
        .arg(Theme::hex(tc.border)));
    toolbar->setObjectName(QStringLiteral("timelineToolbar"));

    auto* toolbarLayout = new QHBoxLayout(toolbar);
    toolbarLayout->setContentsMargins(6, 0, 6, 0);
    toolbarLayout->setSpacing(2);

    m_timelineTimecode = new QLabel(QStringLiteral("00;00;00;00"));
    m_timelineTimecode->setAlignment(Qt::AlignCenter);
    m_timelineTimecode->setFixedWidth(100);
    m_timelineTimecode->setFixedHeight(22);
    m_timelineTimecode->setStyleSheet(QStringLiteral(
        "QLabel { font-family: 'Consolas', monospace; font-size: 12px; "
        "font-weight: bold; color: %1; background: %2; "
        "padding: 1px 4px; border-radius: 2px; }")
        .arg(Theme::hex(tc.textBright))
        .arg(Theme::hex(tc.surface0)));
    toolbarLayout->addWidget(m_timelineTimecode);
    toolbarLayout->addSpacing(8);

    QString tbIconStyle = QStringLiteral(
        "QToolButton { background: transparent; color: %1; border: none; "
        "padding: 2px; font-size: 14px; min-width: 24px; min-height: 24px; }"
        "QToolButton:hover { background: %2; border-radius: 3px; }"
        "QToolButton:checked { color: %3; background: %4; border-radius: 3px; }")
        .arg(Theme::hex(tc.textSecondary))
        .arg(Theme::hex(tc.surface3))
        .arg(Theme::hex(tc.accent))
        .arg(Theme::hex(tc.accentSubtle));

    auto* btnNest = new TimelineToolbarButton(TimelineToolbarButton::Nest);
    btnNest->setText(QStringLiteral("\u29C9"));
    btnNest->setToolTip(tr("Insert or overwrite sequences as nests or individual clips"));
    btnNest->setCheckable(true);
    btnNest->setStyleSheet(tbIconStyle);
    toolbarLayout->addWidget(btnNest);

    auto* btnSnap = new TimelineToolbarButton(TimelineToolbarButton::Snap);
    btnSnap->setText(QStringLiteral("\U0001F9F2"));
    btnSnap->setToolTip(tr("Snap in Timeline (N)"));
    btnSnap->setCheckable(true);
    btnSnap->setChecked(true);
    btnSnap->setStyleSheet(tbIconStyle);
    toolbarLayout->addWidget(btnSnap);

    auto* btnLinked = new TimelineToolbarButton(TimelineToolbarButton::Link);
    btnLinked->setText(QStringLiteral("\U0001F517"));
    btnLinked->setToolTip(tr("Linked Selection"));
    btnLinked->setCheckable(true);
    btnLinked->setChecked(true);
    btnLinked->setStyleSheet(tbIconStyle);
    toolbarLayout->addWidget(btnLinked);

    auto* btnMarker = new TimelineToolbarButton(TimelineToolbarButton::Marker);
    btnMarker->setText(QStringLiteral("\u2666"));
    btnMarker->setToolTip(tr("Add Marker (M)"));
    btnMarker->setStyleSheet(tbIconStyle);
    toolbarLayout->addWidget(btnMarker);

    auto* btnCC = new TimelineToolbarButton(TimelineToolbarButton::Captions);
    btnCC->setText(QStringLiteral("CC"));
    btnCC->setToolTip(tr("Caption Track Options"));
    btnCC->setStyleSheet(QStringLiteral(
        "QToolButton { background: transparent; color: %1; border: 1px solid %1; "
        "padding: 1px 3px; font-size: 11px; font-weight: bold; min-width: 22px; "
        "min-height: 16px; border-radius: 2px; }"
        "QToolButton:hover { background: %2; color: %3; border-color: %3; }")
        .arg(Theme::hex(tc.textSecondary))
        .arg(Theme::hex(tc.surface3))
        .arg(Theme::hex(tc.textPrimary)));
    toolbarLayout->addWidget(btnCC);

    auto* spacer = new QWidget;
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    toolbarLayout->addWidget(spacer);

    auto* zoomLabel = new QLabel(QStringLiteral("\u2212"));
    zoomLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 12px; padding: 0 2px;")
        .arg(Theme::hex(tc.textTertiary)));
    toolbarLayout->addWidget(zoomLabel);

    auto* zoomSlider = new QSlider(Qt::Horizontal);
    zoomSlider->setRange(10, 500);
    zoomSlider->setValue(100);
    zoomSlider->setFixedWidth(120);
    zoomSlider->setToolTip("Timeline Zoom");
    zoomSlider->setStyleSheet(QStringLiteral(
        "QSlider::groove:horizontal { background: %1; height: 4px; border-radius: 2px; }"
        "QSlider::handle:horizontal { background: %2; width: 10px; margin: -3px 0; border-radius: 5px; }"
        "QSlider::handle:horizontal:hover { background: %3; }")
        .arg(Theme::hex(tc.border))
        .arg(Theme::hex(tc.textSecondary))
        .arg(Theme::hex(tc.textPrimary)));
    toolbarLayout->addWidget(zoomSlider);

    auto* zoomPlusLabel = new QLabel(QStringLiteral("+"));
    zoomPlusLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 12px; padding: 0 2px;")
        .arg(Theme::hex(tc.textTertiary)));
    toolbarLayout->addWidget(zoomPlusLabel);

    // Connect zoom slider to timeline layout engine
    connect(zoomSlider, &QSlider::valueChanged, this, [this](int value) {
        if (m_destroying.load(std::memory_order_acquire)) return;
        if (m_timelinePanel) {
            m_timelinePanel->layoutEngine().setPixelsPerSecond(static_cast<double>(value));
            m_timelinePanel->update();
            for (auto* child : m_timelinePanel->findChildren<QWidget*>())
                child->update();
        }
    });

    // Connect Snap toggle. The N key toggles snapping too; the button
    // follows TimelinePanel::snappingChanged (createCentralWidget).
    connect(btnSnap, &QToolButton::toggled, this, [this](bool checked) {
        if (m_destroying.load(std::memory_order_acquire)) return;
        if (m_timelinePanel) m_timelinePanel->setSnappingEnabled(checked);
    });
    m_snapButton = btnSnap;

    // Connect linked selection toggle
    connect(btnLinked, &QToolButton::toggled, this, [this](bool checked) {
        if (m_destroying.load(std::memory_order_acquire)) return;
        if (m_timelinePanel) {
            m_timelinePanel->setLinkedSelectionEnabled(checked);
        }
    });

    // Connect Add Marker button
    connect(btnMarker, &QToolButton::clicked, this, [this]() {
        if (m_destroying.load(std::memory_order_acquire)) return;
        if (m_timeline && m_playbackController && m_commandStack) {
            int64_t tick = m_playbackController->currentTick();
            m_commandStack->execute(
                std::make_unique<AddMarkerCommand>(m_timeline, tick, "Marker"));
            if (m_timelinePanel) m_timelinePanel->update();
        }
    });

    // Connect Nest Sequences toggle
    connect(btnNest, &QToolButton::toggled, this, [this, btnNest](bool checked) {
        if (m_destroying.load(std::memory_order_acquire)) return;
        btnNest->setToolTip(checked
            ? tr("Insert sequences as nested clips")
            : tr("Insert sequences as individual clips"));
        if (m_timelinePanel)
            m_timelinePanel->setNestSequencesEnabled(checked);
    });

    // Connect Caption Track Options button
    connect(btnCC, &QToolButton::clicked, this, [this, btnCC]() {
        if (m_destroying.load(std::memory_order_acquire)) return;
        QMenu menu(btnCC);
        menu.setStyleSheet(QStringLiteral(
            "QMenu { background: %1; color: %2; border: 1px solid %3; }"
            "QMenu::item:selected { background: %4; }")
            .arg(Theme::hex(Theme::colors().surface1),
                 Theme::hex(Theme::colors().textPrimary),
                 Theme::hex(Theme::colors().border),
                 Theme::hex(Theme::colors().accent)));
        // The caption track is created from the Captions panel
        // ("Add Captions to Timeline"); this button only toggles its
        // visibility. Disable the toggles when no caption track exists.
        const bool hasCaptionTrack = m_timeline && m_timeline->captionTrack();
        QAction* aHide = menu.addAction(tr("Hide Captions Track"), this, [this]() {
            if (m_destroying.load(std::memory_order_acquire)) return;
            if (m_timelinePanel) m_timelinePanel->setCaptionTrackVisible(false);
            invalidateCompositeCache();
            if (m_programMonitor) m_programMonitor->requestRefresh();
        });
        QAction* aShow = menu.addAction(tr("Show Captions Track"), this, [this]() {
            if (m_destroying.load(std::memory_order_acquire)) return;
            if (m_timelinePanel) m_timelinePanel->setCaptionTrackVisible(true);
            invalidateCompositeCache();
            if (m_programMonitor) m_programMonitor->requestRefresh();
        });
        aHide->setEnabled(hasCaptionTrack);
        aShow->setEnabled(hasCaptionTrack);
        menu.exec(btnCC->mapToGlobal(QPoint(0, btnCC->height())));
    });

    return toolbar;
}

} // namespace rt
