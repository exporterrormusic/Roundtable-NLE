/*
 * EffectControlsPanelUI.cpp -- EffectControlsPanel ctor, createScrubby,
 * setupUI, and drag/drop. (PropertyRow -> ...PropertyRow.cpp;
 *  KeyframeTimeline -> ...KeyframeTimeline.cpp)
 */

#include "panels/effects/EffectControlsPanel.h"
#include "widgets/ScrubbySpinBox.h"
#include "Theme.h"
#include "panels/effects/EffectControlsStyle.h"

#include "timeline/Clip.h"
#include "timeline/KeyframeTrack.h"
#include "command/CommandStack.h"
#include "edit/EditSession.h"
#include "command/LambdaCommand.h"
#include "command/commands/KeyframeCmds.h"
#include "command/commands/EffectCommands.h"
#include "effects/Effect.h"

#include <QFrame>
#include <QGridLayout>
#include <QPushButton>
#include <QPainter>
#include <QPainterPath>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QMimeData>
#include <QScrollBar>
#include <QSplitter>
#include <QApplication>
#include <QMenu>
#include <QAction>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>

namespace rt {

// ═════════════════════════════════════════════════════════════════════════════
//  EffectControlsPanel
// ═════════════════════════════════════════════════════════════════════════════

EffectControlsPanel::EffectControlsPanel(QWidget* parent)
    : QWidget(parent)
{
    setFocusPolicy(Qt::ClickFocus);
    setAcceptDrops(true);
    setupUI();
    syncInspectorAppearance();
}

EffectControlsPanel::~EffectControlsPanel() = default;

void EffectControlsPanel::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::StyleChange || event->type() == QEvent::ParentChange)
        syncInspectorAppearance();
}

void EffectControlsPanel::syncInspectorAppearance()
{
    if (!m_splitterContainer) return;
    const bool compact = WorkspaceTheme::enabled(this);
    if (m_compactInspector == compact) return;
    m_compactInspector = compact;

    // Keep the keyframe lanes beside their rows, with the existing draggable
    // splitter. Wide third-party controls can still be reached by scrolling.
    auto& outgoing = compact ? m_standardSplitterState : m_compactSplitterState;
    const auto& incoming = compact ? m_compactSplitterState : m_standardSplitterState;
    outgoing = m_splitter->saveState();
    effectStyle::refreshHeights(this, compact);
    if (m_blendModeCombo) {
        const int padding = compact ? 0 : 2;
        m_blendModeCombo->parentWidget()->layout()->setContentsMargins(36, padding, 6, padding);
    }
    m_scrollArea->setMinimumWidth(compact ? 248 : 380);
    m_scrollArea->setHorizontalScrollBarPolicy(compact ? Qt::ScrollBarAsNeeded
                                                     : Qt::ScrollBarAlwaysOff);
    m_kfTimeline->setMinimumWidth(compact ? 48 : 100);
    // A long clip label can shrink without forcing both monitors narrower.
    m_clipNameLabel->setMinimumWidth(compact ? 1 : 0);
    if (!incoming.isEmpty()) {
        m_splitter->restoreState(incoming);
    } else if (compact) {
        m_splitter->setSizes({280, 48});
    }
    m_kfTimeline->update();
}

void EffectControlsPanel::beginWidgetEdit()
{
    if (m_widgetEdit.active() || !m_timeline || !m_commandStack) return;
    if (EditSession* edits = m_commandStack->editSession())
        m_widgetEdit = EditGesture(*edits, "Effect Controls", *m_timeline);
}

void EffectControlsPanel::endWidgetEdit()
{
    // Each widget's own commit push names the step (CommandStack absorbs it).
    m_widgetEdit.commit();
}

ScrubbySpinBox* EffectControlsPanel::createScrubby(double min, double max,
                                                    double step, int decimals,
                                                    const QString& suffix)
{
    const auto& tc = Theme::colors();
    auto* spin = new ScrubbySpinBox(this);
    spin->setRange(min, max);
    spin->setScrubStep(step);
    spin->setSingleStep(step);
    spin->setDecimals(decimals);
    effectStyle::setHeight(spin, 22, 20);
    if (!suffix.isEmpty())
        spin->setSuffix(suffix);

    // Blue values like Premiere Pro
    spin->setStyleSheet(QStringLiteral(
        "QDoubleSpinBox { color: %1; background: transparent; border: none;"
        "  font-size: %2px; padding: 0 2px; }"
        "QDoubleSpinBox::up-button, QDoubleSpinBox::down-button { width: 0; }")
        .arg(Theme::hex(tc.accent))
        .arg(Theme::typography().sizeXs) + WorkspaceTheme::scrubbyRules()
        + effectStyle::scoped(QStringLiteral("QDoubleSpinBox"),
              QStringLiteral("font-size: 12px; font-weight: 400; min-width: 36px;")));
    return spin;
}

void EffectControlsPanel::setupUI()
{
    const auto& tc = Theme::colors();
    const auto& dark = WorkspaceTheme::colors(true);
    const auto& m  = Theme::metrics();

    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    // ── Header row (clip name + colored type badge) ─────────────────────
    auto* headerBar = new QWidget(this);
    effectStyle::setHeight(headerBar, 28, 25);
    headerBar->setStyleSheet(QStringLiteral("QWidget { background: %1; border-bottom: 1px solid %2; }")
        .arg(Theme::hex(tc.surface2), Theme::hex(tc.border))
        + effectStyle::scoped(QStringLiteral("QWidget"),
              QStringLiteral("background: %1; border-color: %2;").arg(dark.surface0.name(), dark.border.name())));
    auto* headerLayout = new QHBoxLayout(headerBar);
    headerLayout->setContentsMargins(m.spacingMd, 0, m.spacingMd, 0);
    headerLayout->setSpacing(m.spacingMd);

    m_clipNameLabel = new QLabel("No clip selected", headerBar);
    m_clipNameLabel->setStyleSheet(effectStyle::sectionTitle());
    headerLayout->addWidget(m_clipNameLabel);

    headerLayout->addStretch();

    m_clipTypeLabel = new QLabel(headerBar);
    m_clipTypeLabel->setStyleSheet(QStringLiteral(
        "QLabel { color: %1; font-size: %3px; font-weight: bold; "
        "background: %2; border-radius: %4px; padding: 1px 6px; }")
        .arg(Theme::hex(tc.textPrimary), Theme::hex(tc.accentDim))
        .arg(Theme::typography().sizeXxs)
        .arg(m.radiusSm));
    headerLayout->addWidget(m_clipTypeLabel);

    mainLayout->addWidget(headerBar);

    // ── Search / filter bar ─────────────────────────────────────────────
    auto* searchBar = new QWidget(this);
    searchBar->setFixedHeight(26);
    searchBar->setStyleSheet(QStringLiteral("QWidget { background: %1; border-bottom: 1px solid %2; }")
        .arg(Theme::hex(tc.surface1), Theme::hex(tc.border))
        + effectStyle::scoped(QStringLiteral("QWidget"),
              QStringLiteral("background: %1; border-color: %2;").arg(dark.surface0.name(), dark.border.name())));
    auto* searchLayout = new QHBoxLayout(searchBar);
    searchLayout->setContentsMargins(m.spacingMd, 2, m.spacingMd, 2);
    searchLayout->setSpacing(m.spacingXs);

    m_searchField = new QLineEdit(searchBar);
    m_searchField->setPlaceholderText(QStringLiteral("\U0001F50D Filter properties\u2026"));
    m_searchField->setClearButtonEnabled(true);
    m_searchField->setFixedHeight(20);
    m_searchField->setStyleSheet(
        QStringLiteral("QLineEdit { background: %1; color: %2; border: 1px solid %3; "
                       "border-radius: %4px; padding: 1px 4px; font-size: %6px; }"
                       "QLineEdit:focus { border: 1px solid %5; }")
            .arg(Theme::hex(tc.inputBg), Theme::hex(tc.text),
                 Theme::hex(tc.controlBorder),
                 QString::number(m.radiusSm),
                 Theme::hex(tc.accent))
            .arg(Theme::typography().sizeXs)
        + effectStyle::scoped(QStringLiteral("QLineEdit"),
              QStringLiteral("color: %1; background: %2; border-color: %3; font-size: 12px;")
                  .arg(dark.text.name(), dark.inputBg.name(), dark.border.name()))
        + effectStyle::scoped(QStringLiteral("QLineEdit:focus"),
              QStringLiteral("border-color: %1;").arg(dark.inputBorderFocus.name())));
    searchLayout->addWidget(m_searchField, 1);

    connect(m_searchField, &QLineEdit::textChanged, this, [this](const QString& text) {
        QString filter = text.trimmed().toLower();
        for (auto& sec : m_sectionArrows) {
            bool sectionMatch = filter.isEmpty()
                || sec.title.toLower().contains(filter);
            // Show/hide child rows based on filter match
            for (auto* child : sec.children) {
                auto* row = qobject_cast<PropertyRow*>(child);
                if (row) {
                    bool match = filter.isEmpty()
                        || row->propertyName().toLower().contains(filter)
                        || sectionMatch;
                    // Scale Width stays hidden while Uniform Scale is on,
                    // even when the filter would otherwise show it.
                    if (row == m_scaleWRow && m_uniformScaleCheck
                            && m_uniformScaleCheck->isChecked()) {
                        match = false;
                    }
                    row->setVisible(match);
                } else {
                    child->setVisible(sectionMatch || filter.isEmpty());
                }
            }
            // Show section header if any child is visible or filter matches section name
            bool anyVisible = false;
            for (auto* child : sec.children)
                if (child->isVisible()) { anyVisible = true; break; }
            sec.header->setVisible(anyVisible || sectionMatch);
        }
    });

    mainLayout->addWidget(searchBar);

    // ── Splitter: left (property tree) | right (keyframe timeline) ──────
    m_splitter = new QSplitter(Qt::Horizontal, this);
    m_splitter->setChildrenCollapsible(false);
    Theme::styleThinSplitter(m_splitter, 2, tc.border, tc.accent);

    // -- Left: scroll area with property sections ────────────────────────
    m_scrollArea = new QScrollArea;
    m_scrollArea->setWidgetResizable(true);
    m_scrollArea->setMinimumWidth(380);
    m_scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scrollArea->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_scrollArea->setStyleSheet(QStringLiteral(
        "QScrollArea { background: %1; border: none; }")
        .arg(Theme::hex(tc.surface1))
        + effectStyle::scoped(QStringLiteral("QScrollArea"),
              QStringLiteral("background: %1;").arg(dark.surface0.name())));

    m_propContainer = new QWidget;
    m_propContainer->setObjectName(QStringLiteral("InspectorTree"));
    m_propContainer->setStyleSheet(
        effectStyle::scoped(QStringLiteral("#InspectorTree"), QStringLiteral("background: #1e1e1e;")));
    m_propLayout = new QVBoxLayout(m_propContainer);
    m_propLayout->setContentsMargins(0, 0, 0, 0);
    m_propLayout->setSpacing(0);
    m_scrollArea->setWidget(m_propContainer);

    // -- Right: keyframe timeline ────────────────────────────────────────
    m_kfTimeline = new KeyframeTimeline;
    m_kfTimeline->setCommandStack(m_commandStack);

    m_splitter->addWidget(m_scrollArea);
    m_splitter->addWidget(m_kfTimeline);
    m_splitter->setStretchFactor(0, 2);  // property tree gets more space
    m_splitter->setStretchFactor(1, 3);

    // Sync scroll position to keyframe timeline
    connect(m_scrollArea->verticalScrollBar(), &QScrollBar::valueChanged,
            m_kfTimeline, &KeyframeTimeline::setScrollOffset);

    // Mini-timeline scrub → seek the playback controller
    connect(m_kfTimeline, &KeyframeTimeline::playheadScrubbed,
            this, &EffectControlsPanel::seekRequested);

    // Keyframe moved or deleted in the mini-timeline. Re-evaluate every
    // bound track at the playhead so spinbox values reflect the keyframes'
    // new positions live, not just on release.
    connect(m_kfTimeline, &KeyframeTimeline::keyframeChanged,
            this, [this]() {
        syncValuesFromClip();
        emit propertyChanged();
    });
    connect(m_kfTimeline, &KeyframeTimeline::maskPathChanged,
            this, &EffectControlsPanel::maskChanged);
    // One Delete / copy target at a time (Premiere): selecting keyframes
    // drops a selected effect or mask; selecting those drops the keyframes.
    connect(m_kfTimeline, &KeyframeTimeline::keyframesSelected,
            this, [this]() {
        m_selectedEffectIndex = -1;
        m_selectedAudioFxIndex = -1;
        m_hasSelectedMask = false;
        m_selectedMaskEffectId = 0;
        m_selectedMaskId = 0;
        m_opacitySelected = false;
        refreshMaskOwnerHighlight();
    });

    // ── Empty state label ───────────────────────────────────────────────
    m_emptyLabel = new QLabel(tr("Select a clip to view properties"), this);
    m_emptyLabel->setAlignment(Qt::AlignCenter);
    m_emptyLabel->setStyleSheet(QStringLiteral(
        "QLabel { color: %1; font-size: 13px; background: %2; border: none; }")
        .arg(Theme::hex(tc.textTertiary), Theme::hex(tc.surface1))
        + effectStyle::scoped(QStringLiteral("QLabel"),
              QStringLiteral("color: %1; background: %2; font-size: 12px;").arg(dark.textSecondary.name(), dark.surface0.name())));

    // Stack splitter + empty label — show one at a time
    m_splitterContainer = new QWidget(this);
    auto* stackLayout = new QVBoxLayout(m_splitterContainer);
    stackLayout->setContentsMargins(0, 0, 0, 0);
    stackLayout->setSpacing(0);
    stackLayout->addWidget(m_splitter, 1);
    stackLayout->addWidget(m_emptyLabel, 1);
    m_splitter->hide();
    m_emptyLabel->show();

    mainLayout->addWidget(m_splitterContainer, 1);

    // ── Footer (live timecode display) ──────────────────────────────────
    auto* footer = new QWidget(this);
    footer->setFixedHeight(22);
    footer->setStyleSheet(QStringLiteral("QWidget { background: %1; border-top: 1px solid %2; }")
        .arg(Theme::hex(tc.surface2), Theme::hex(tc.border))
        + effectStyle::scoped(QStringLiteral("QWidget"),
              QStringLiteral("background: #1e1e1e; border-color: #303030;")));
    auto* footerLayout = new QHBoxLayout(footer);
    footerLayout->setContentsMargins(m.spacingMd, 0, m.spacingMd, 0);
    footerLayout->setSpacing(0);

    m_footerTimecodeLabel = new QLabel("00:00:00;00", footer);
    m_footerTimecodeLabel->setStyleSheet(QStringLiteral(
        "QLabel { color: %1; font-size: %2px; font-family: Consolas; background: transparent; }")
        .arg(Theme::hex(tc.textSecondary))
        .arg(Theme::typography().sizeXxs)
        + effectStyle::scoped(QStringLiteral("QLabel"),
              QStringLiteral("color: #249aff; font-size: 11px;")));
    footerLayout->addWidget(m_footerTimecodeLabel);
    footerLayout->addStretch();

    // "Remove All Keyframes" clears clip, effect, mask, and graphic-layer
    // animation in one undoable step.
    auto* removeAllKfBtn = new QPushButton(tr("Remove All Keyframes"), footer);
    m_removeAllKfBtn = removeAllKfBtn;
    removeAllKfBtn->hide();   // nothing to clear until a clip is shown
    removeAllKfBtn->setCursor(Qt::PointingHandCursor);
    removeAllKfBtn->setToolTip(
        tr("Clear every clip, effect, mask, and layer keyframe"));
    removeAllKfBtn->setStyleSheet(QStringLiteral(
        "QPushButton { color: %1; font-size: %3px; background: transparent; border: none; padding: 0 2px; }"
        "QPushButton:hover { color: %2; }")
        .arg(Theme::hex(tc.textSecondary), Theme::hex(tc.textBright))
        .arg(Theme::typography().sizeXxs)
        + effectStyle::scoped(QStringLiteral("QPushButton:!hover"),
              QStringLiteral("color: #989898; font-size: 11px;"))
        + effectStyle::scoped(QStringLiteral("QPushButton:hover"),
              QStringLiteral("font-size: 12px;")));
    connect(removeAllKfBtn, &QPushButton::clicked,
            this, &EffectControlsPanel::removeAllKeyframes);
    footerLayout->addWidget(removeAllKfBtn);

    mainLayout->addWidget(footer);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Drag & Drop — accept effects dragged from the Effects panel
// ═════════════════════════════════════════════════════════════════════════════

static bool isEffectDrop(const QMimeData* m)
{
    return m->hasFormat(QStringLiteral("application/x-roundtable-effect"))
        || m->hasFormat(QStringLiteral("application/x-roundtable-glitch-preset"));
}

/// A mask header dragged within Effect Controls (reassign its owner).
static bool isMaskAssignDrop(const QMimeData* m)
{
    return m->hasFormat(QStringLiteral("application/x-roundtable-mask"));
}

void EffectControlsPanel::dragEnterEvent(QDragEnterEvent* event)
{
    if ((isEffectDrop(event->mimeData()) || isMaskAssignDrop(event->mimeData()))
        && m_clip) {
        event->acceptProposedAction();
    }
}

void EffectControlsPanel::dragMoveEvent(QDragMoveEvent* event)
{
    if (isMaskAssignDrop(event->mimeData()) && m_clip) {
        quint64 effectId = 0;
        bool unassigned = false;
        QWidget* target = maskDropTargetAt(event->position().toPoint(),
                                           effectId, unassigned);
        setMaskDropHighlight(target);
        if (target) event->acceptProposedAction();
        else event->ignore();
        return;
    }
    if (isEffectDrop(event->mimeData()) && m_clip) {
        event->acceptProposedAction();
    }
}

void EffectControlsPanel::dragLeaveEvent(QDragLeaveEvent* event)
{
    setMaskDropHighlight(nullptr);
    QWidget::dragLeaveEvent(event);
}

void EffectControlsPanel::dropEvent(QDropEvent* event)
{
    if (isMaskAssignDrop(event->mimeData())) {
        setMaskDropHighlight(nullptr);
        const QList<QByteArray> parts = event->mimeData()
            ->data(QStringLiteral("application/x-roundtable-mask")).split(':');
        quint64 effectId = 0;
        bool unassigned = false;
        if (m_clip && parts.size() == 2
            && maskDropTargetAt(event->position().toPoint(), effectId, unassigned)) {
            assignMask(parts[0].toULongLong(), parts[1].toULongLong(),
                       effectId, unassigned);
            event->acceptProposedAction();
        }
        return;
    }
    if (!m_clip || !m_commandStack || !m_timeline) return;
    auto& stack = m_clip->effects();

    // Glitch preset: a curated multi-effect macro applied as one undo step.
    if (event->mimeData()->hasFormat(QStringLiteral("application/x-roundtable-glitch-preset"))) {
        bool ok = false;
        int presetId = event->mimeData()
            ->data(QStringLiteral("application/x-roundtable-glitch-preset")).toInt(&ok);
        if (!ok) return;
        if (auto cmd = makeAddGlitchPresetCommand(&stack, static_cast<GlitchPreset>(presetId))) {
            executeTimelineEdit(m_commandStack, nullptr, std::move(cmd));
            refresh();
            emit propertyChanged();
        }
        event->acceptProposedAction();
        return;
    }

    if (!event->mimeData()->hasFormat(QStringLiteral("application/x-roundtable-effect"))) return;

    QByteArray effectData = event->mimeData()->data(QStringLiteral("application/x-roundtable-effect"));
    bool ok = false;
    int effectType = effectData.toInt(&ok);
    if (!ok) return;

    auto type = static_cast<EffectType>(effectType);

    executeTimelineEdit(m_commandStack, nullptr, 
        std::make_unique<AddEffectCommand>(&stack, type));

    refresh();
    emit propertyChanged();

    spdlog::info("EffectControlsPanel: added effect '{}' via drop",
                 effectTypeName(type));
    event->acceptProposedAction();
}

} // namespace rt
