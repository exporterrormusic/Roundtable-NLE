/*
 * MonitorUiKit.cpp — shared widget builders for the monitor panels.
 * See MonitorUiKit.h.
 */

#include "panels/monitors/MonitorUiKit.h"

#include "ShortcutManager.h"
#include "Theme.h"
#include "UiScale.h"
#include "WorkspaceTheme.h"
#include "widgets/TransportButton.h"

#include <QAction>
#include <QComboBox>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPainter>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QWidget>

#include <algorithm>

namespace rt {
namespace monitorui {

namespace {
// Row-button properties read by applyShortcutTooltips().
constexpr const char* kMonitorButtonNameProperty = "rtMonitorButtonName";
constexpr const char* kMonitorButtonActionProperty   = "rtMonitorButtonAction";
constexpr const char* kMonitorButtonKeyProperty   = "rtMonitorButtonKey";
constexpr const char* kMonitorTooltipsWatchedProperty = "rtMonitorTooltipsWatched";

QString monitorRowStyle(const char* objectName)
{
    return QStringLiteral("#%1 { background: %2; }"
                          "QWidget[rtDarkerWorkspace=\"true\"] #%1 { background: %3; }")
        .arg(QLatin1String(objectName))
        .arg(Theme::hex(Theme::colors().surface0))
        .arg(WorkspaceTheme::colors(true).surface0.name());
}

// The combo itself still owns the popup, tooltip, selected item and all input.
// Only replace its closed face, where the application QSS arrow is a solid bar.
class MonitorCombo final : public QComboBox
{
public:
    using QComboBox::QComboBox;

    QSize sizeHint() const override
    {
        return WorkspaceTheme::enabled(this)
            ? QSize(minimumWidth(), 24) : QComboBox::sizeHint();
    }

    QSize minimumSizeHint() const override
    {
        return WorkspaceTheme::enabled(this) ? sizeHint() : QComboBox::minimumSizeHint();
    }

protected:
    void paintEvent(QPaintEvent* event) override
    {
        if (!WorkspaceTheme::enabled(this)) {
            QComboBox::paintEvent(event);
            return;
        }
        const auto& c = WorkspaceTheme::colors(true);
        QPainter p(this);
        const bool active = isEnabled() && (underMouse() || hasFocus());
        p.fillRect(rect(), active ? QColor(45, 45, 45) : c.surface0);
        QFont f = font();
        f.setPixelSize(12);
        p.setFont(f);
        const int inset = 4;
        const QRect area = rect().adjusted(inset, 0, -inset - 13, 0);
        const auto text = p.fontMetrics().elidedText(currentText(), Qt::ElideRight, area.width());
        p.setPen(!isEnabled() ? c.textDisabled : active ? QColor(199, 199, 199) : QColor(158, 158, 158));
        p.drawText(area, Qt::AlignLeft | Qt::AlignVCenter, text);
        p.setRenderHint(QPainter::Antialiasing);
        const double x = area.left() + p.fontMetrics().horizontalAdvance(text) + 8;
        const double y = height() * 0.5, s = 3;
        p.setPen(QPen(p.pen().color(), 1.3, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawPolyline(QPolygonF{{x - s, y - s / 2}, {x, y + s / 2}, {x + s, y - s / 2}});
    }
};

// Keep editable and read-only clocks the same width when switching modes.
template<class Base>
class MonitorClock final : public Base
{
public:
    explicit MonitorClock(QWidget* parent) : Base(parent)
    {
        updateWidth();
        QObject::connect(UiScale::Notifier::instance(), &UiScale::Notifier::factorChanged,
                         this, &MonitorClock::updateWidth);
    }

protected:
    void changeEvent(QEvent* event) override
    {
        Base::changeEvent(event);
        if (event->type() == QEvent::StyleChange || event->type() == QEvent::ParentChange)
            updateWidth();
    }

private:
    void updateWidth() { this->setFixedWidth(WorkspaceTheme::enabled(this) ? 96 : UiScale::px(112)); }
};

QString clockStyle(const char* type, bool duration = false)
{
    return QStringLiteral(
        "QWidget[rtDarkerWorkspace=\"true\"] %1 { font-size: 12px; font-weight: 400; color: %2; padding: 0; }")
        .arg(QLatin1String(type)).arg(duration ? QStringLiteral("#aaaaaa") : WorkspaceTheme::colors(true).accent.name());
}

// Spread the two different sets of transport controls across a similar span.
// Give the space back as a dock narrows, without shrinking the hit targets.
class MonitorButtonRow final : public QWidget
{
public:
    using QWidget::QWidget;

    QSize minimumSizeHint() const override
    {
        auto hint = QWidget::minimumSizeHint();
        if (!layout() || !WorkspaceTheme::enabled(this)) return hint;
        // Wide monitors distribute surplus space between the buttons.
        // Do not bake those gaps into the dock's next minimum width.
        int visible = 0;
        for (int i = 0; i < layout()->count(); ++i) {
            auto* item = layout()->itemAt(i);
            if (item->widget() && !item->isEmpty()) ++visible;
        }
        hint.rwidth() -= std::max(0, visible - 1) * std::max(0, layout()->spacing());
        return hint;
    }

protected:
    bool event(QEvent* event) override
    {
        const bool result = QWidget::event(event);
        if (layout() && (event->type() == QEvent::Show || event->type() == QEvent::Resize ||
                         event->type() == QEvent::StyleChange))
            updateSpacing();
        return result;
    }

private:
    void updateSpacing()
    {
        auto* row = layout();
        const bool dual = WorkspaceTheme::enabled(this);
        const int groupGap = dual ? 6 : UiScale::px(20);
        const int x = dual ? 8 : UiScale::px(8);
        const int y = dual ? 4 : UiScale::px(4);
        row->setContentsMargins(x, y, x, y);
        int room = std::min(width() - row->contentsMargins().left() - row->contentsMargins().right(),
                            476);
        int buttons = 0;
        bool changed = false;
        for (int i = 0; i < row->count(); ++i) {
            auto* item = row->itemAt(i);
            if (auto* button = item->widget()) {
                room -= button->minimumWidth();
                ++buttons;
            } else if (auto* gap = item->spacerItem();
                       gap && gap->sizePolicy().horizontalPolicy() == QSizePolicy::Fixed) {
                if (gap->sizeHint().width() != groupGap) {
                    gap->changeSize(groupGap, 0, QSizePolicy::Fixed, QSizePolicy::Minimum);
                    changed = true;
                }
                room -= groupGap;
            }
        }
        const int spacing = dual && buttons > 1
            ? std::clamp(room / (buttons - 1), 0, 18) : UiScale::px(2);
        if (spacing != row->spacing()) row->setSpacing(spacing);
        else if (changed) row->invalidate();
    }
};

} // namespace

QString comboStyle()
{
    return rt::UiScale::scaleStyleSheet(QStringLiteral(
        "QComboBox { background: %1; border: 1px solid %2; "
        "border-radius: 2px; color: %3; font-size: %4px; "
        "padding: 2px 6px; }"
        "QComboBox::drop-down { border: none; width: 16px; }")
        .arg(Theme::hex(Theme::colors().surface2))
        .arg(Theme::hex(Theme::colors().controlBorder))
        .arg(Theme::hex(Theme::colors().textPrimary))
        .arg(Theme::typography().sizeXs));
}

QWidget* makeViewSpacer(QWidget* parent, int heightPx)
{
    auto* spacer = new QWidget(parent);
    rt::UiScale::setScaledFixedHeight(spacer, heightPx);
    spacer->setObjectName(QStringLiteral("MonitorViewSpacer"));
    spacer->setStyleSheet(monitorRowStyle("MonitorViewSpacer"));
    return spacer;
}

QWidget* makeInfoRow(QWidget* parent, QHBoxLayout** outLayout)
{
    auto* row = new QWidget(parent);
    row->setObjectName(QStringLiteral("MonitorInfoRow"));
    rt::UiScale::setScaledFixedHeight(row, 30);
    row->setStyleSheet(monitorRowStyle("MonitorInfoRow"));

    auto* layout = new QHBoxLayout(row);
    layout->setContentsMargins(rt::UiScale::px(8), rt::UiScale::px(3),
                               rt::UiScale::px(8), rt::UiScale::px(3));
    layout->setSpacing(rt::UiScale::px(6));
    if (outLayout) *outLayout = layout;
    return row;
}

QWidget* makeButtonRow(QWidget* parent, QHBoxLayout** outLayout)
{
    auto* row = new MonitorButtonRow(parent);
    row->setObjectName(QStringLiteral("MonitorButtonRow"));
    rt::UiScale::setScaledFixedHeight(row, 34);
    row->setStyleSheet(monitorRowStyle("MonitorButtonRow"));

    auto* layout = new QHBoxLayout(row);
    layout->setContentsMargins(rt::UiScale::px(8), rt::UiScale::px(4),
                               rt::UiScale::px(8), rt::UiScale::px(4));
    layout->setSpacing(rt::UiScale::px(2));
    layout->addStretch();
    if (outLayout) *outLayout = layout;
    return row;
}

void addButtonGroupGap(QHBoxLayout* layout)
{
    layout->addSpacing(rt::UiScale::px(20));
}

void finishButtonRow(QHBoxLayout* layout)
{
    layout->addStretch();
}

TransportButton* makeRowButton(QWidget* parent, int icon, const QString& name,
                               const QString& actionId, const QString& fixedKey)
{
    auto* btn = new TransportButton(static_cast<TransportButton::Icon>(icon), parent);
    rt::UiScale::setScaledFixedSize(btn, 30, 24);
    btn->setProperty(kMonitorButtonNameProperty, name);
    btn->setProperty(kMonitorButtonActionProperty, actionId);
    btn->setProperty(kMonitorButtonKeyProperty, fixedKey);
    btn->setToolTip(fixedKey.isEmpty() ? name
                                       : QStringLiteral("%1 (%2)").arg(name, fixedKey));
    return btn;
}

void applyShortcutTooltips(QWidget* root, const ShortcutManager* shortcuts)
{
    if (!root) return;
    for (auto* btn : root->findChildren<QPushButton*>()) {
        const QString name = btn->property(kMonitorButtonNameProperty).toString();
        if (name.isEmpty()) continue;
        QString key = btn->property(kMonitorButtonKeyProperty).toString();
        const QString actionId = btn->property(kMonitorButtonActionProperty).toString();
        if (shortcuts && !actionId.isEmpty()) {
            if (const ShortcutAction* a = shortcuts->action(actionId))
                key = a->currentKey.toString(QKeySequence::NativeText);
        }
        btn->setToolTip(key.isEmpty() ? name : QStringLiteral("%1 (%2)").arg(name, key));
    }

    if (shortcuts && !root->property(kMonitorTooltipsWatchedProperty).toBool()) {
        root->setProperty(kMonitorTooltipsWatchedProperty, true);
        QObject::connect(shortcuts, &ShortcutManager::shortcutChanged, root,
                         [root, shortcuts]() { applyShortcutTooltips(root, shortcuts); });
    }
}

SettingsMenuKit makeSettingsMenu(QWidget* parent)
{
    SettingsMenuKit kit;
    kit.button = makeRowButton(parent, TransportButton::Settings, QObject::tr("Settings"));
    kit.menu = new QMenu(kit.button);
    kit.loop = kit.menu->addAction(QObject::tr("Loop"));
    kit.loop->setCheckable(true);
    kit.safeMargins = kit.menu->addAction(QObject::tr("Safe Margins"));
    kit.safeMargins->setCheckable(true);
    kit.button->setMenu(kit.menu);
    return kit;
}

QLabel* makeShuttleSpeedLabel(QWidget* parent)
{
    auto* label = new QLabel(parent);
    label->setStyleSheet(rt::UiScale::scaleStyleSheet(QStringLiteral(
        "QLabel { font-family: 'Consolas', monospace; font-size: %1px; "
        "font-weight: 600; color: %2; background: transparent; "
        "padding: 0px 8px; }")
        .arg(Theme::typography().sizeXs)
        .arg(Theme::hex(Theme::colors().warning))));
    rt::UiScale::setScaledMinimumWidth(label, 50);
    label->setAlignment(Qt::AlignCenter);
    label->hide();
    return label;
}

QLabel* makeTimecodeLabel(QWidget* parent)
{
    auto* label = new MonitorClock<QLabel>(parent);
    label->setText(QStringLiteral("00:00:00:00"));
    label->setStyleSheet(rt::UiScale::scaleStyleSheet(QStringLiteral(
        "QLabel { font-family: 'Consolas', monospace; font-size: %1px; "
        "font-weight: 600; color: %2; background: transparent; "
        "padding: 0px 6px 0px 0px; }")
        .arg(Theme::typography().sizeSmall)
        .arg(Theme::hex(Theme::colors().accent))) + clockStyle("QLabel"));
    label->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    label->setCursor(Qt::IBeamCursor);
    label->setToolTip(QObject::tr("Click to enter timecode"));
    return label;
}

QLineEdit* makeTimecodeEdit(QWidget* parent)
{
    auto* edit = new MonitorClock<QLineEdit>(parent);
    edit->setStyleSheet(rt::UiScale::scaleStyleSheet(QStringLiteral(
        "QLineEdit { font-family: 'Consolas', monospace; font-size: %2px; "
        "font-weight: 600; color: %3; background: %1; "
        "border: 1px solid %3; border-radius: 2px; "
        "padding: 0px 6px 0px 0px; }")
        .arg(Theme::hex(Theme::colors().surface2))
        .arg(Theme::typography().sizeSmall)
        .arg(Theme::hex(Theme::colors().accent))) + clockStyle("QLineEdit") +
        QStringLiteral("QWidget[rtDarkerWorkspace=\"true\"] QLineEdit { background: %1; border-color: %2; }")
            .arg(WorkspaceTheme::colors(true).inputBg.name(), WorkspaceTheme::colors(true).dockTitleActive.name()));
    edit->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    edit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("\\d{0,2}:?\\d{0,2}:?\\d{0,2}:?\\d{0,2}")), edit));
    edit->setPlaceholderText(QStringLiteral("HH:MM:SS:FF"));
    edit->hide();
    return edit;
}

QComboBox* makeFitModeCombo(QWidget* parent)
{
    auto* combo = new MonitorCombo(parent);
    combo->addItem(QObject::tr("Fit"));     // 0
    combo->addItem(QObject::tr("Fill"));    // 1
    combo->addItem(QObject::tr("25%"));     // 2
    combo->addItem(QObject::tr("50%"));     // 3
    combo->addItem(QObject::tr("75%"));     // 4
    combo->addItem(QObject::tr("100%"));    // 5
    combo->addItem(QObject::tr("150%"));    // 6
    combo->addItem(QObject::tr("200%"));    // 7
    combo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    combo->setFocusPolicy(Qt::NoFocus);
    combo->setToolTip(QObject::tr("Select Zoom Level"));
    combo->setStyleSheet(comboStyle());
    rt::UiScale::setScaledMinimumWidth(combo, 64);
    rt::UiScale::setScaledFixedHeight(combo, 24);
    return combo;
}

QComboBox* makePlaybackResCombo(QWidget* parent, bool withAuto)
{
    auto* combo = new MonitorCombo(parent);
    combo->addItem(QObject::tr("Full"));
    combo->addItem(QStringLiteral("1/2"));
    combo->addItem(QStringLiteral("1/4"));
    combo->addItem(QStringLiteral("1/8"));
    if (withAuto)
        combo->addItem(QObject::tr("Auto"));
    combo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    combo->setFocusPolicy(Qt::NoFocus);
    combo->setToolTip(QObject::tr("Select Playback Resolution"));
    combo->setStyleSheet(comboStyle());
    rt::UiScale::setScaledMinimumWidth(combo, 58);
    rt::UiScale::setScaledFixedHeight(combo, 24);
    return combo;
}

QLabel* makeZoomLabel(QWidget* parent)
{
    auto* label = new QLabel(QStringLiteral("100%"), parent);
    label->setStyleSheet(rt::UiScale::scaleStyleSheet(QStringLiteral(
        "QLabel { font-family: 'Consolas', monospace; font-size: %2px; "
        "color: %1; padding: 0 4px; background: transparent; }")
        .arg(Theme::hex(Theme::colors().textSecondary))
        .arg(Theme::typography().sizeXxs)));
    rt::UiScale::setScaledMinimumWidth(label, 60);
    label->setAlignment(Qt::AlignCenter);
    label->hide();
    return label;
}

QLabel* makeDurationLabel(QWidget* parent)
{
    auto* label = new MonitorClock<QLabel>(parent);
    label->setText(QStringLiteral("00:00:00:00"));
    label->setStyleSheet(rt::UiScale::scaleStyleSheet(QStringLiteral(
        "QLabel { font-family: 'Consolas', monospace; font-size: %2px; "
        "color: %1; background: transparent; padding: 0px 0px 0px 6px; }")
        .arg(Theme::hex(Theme::colors().textSecondary))
        .arg(Theme::typography().sizeSmall)) + clockStyle("QLabel", true));
    label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    return label;
}

PlaybackGroupKit addPlaybackGroup(QWidget* parent, QHBoxLayout* layout)
{
    PlaybackGroupKit kit;
    kit.goToIn = makeRowButton(parent, TransportButton::GoToIn, QObject::tr("Go to In"),
                               QString::fromLatin1(ShortcutManager::kGoIn));
    kit.stepBack = makeRowButton(parent, TransportButton::StepBack,
                                 QObject::tr("Step Back 1 Frame"),
                                 QString::fromLatin1(ShortcutManager::kFrameBack));
    kit.playPause = makeRowButton(parent, TransportButton::Play, QObject::tr("Play-Stop Toggle"),
                                  QString::fromLatin1(ShortcutManager::kPlayPause));
    kit.stepForward = makeRowButton(parent, TransportButton::StepForward,
                                    QObject::tr("Step Forward 1 Frame"),
                                    QString::fromLatin1(ShortcutManager::kFrameForward));
    kit.goToOut = makeRowButton(parent, TransportButton::GoToOut, QObject::tr("Go to Out"),
                                QString::fromLatin1(ShortcutManager::kGoOut));
    for (auto* b : {kit.goToIn, kit.stepBack, kit.playPause, kit.stepForward, kit.goToOut})
        layout->addWidget(b, 0, Qt::AlignVCenter);
    return kit;
}

MarkGroupKit addMarkGroup(QWidget* parent, QHBoxLayout* layout)
{
    // M, I and O are fixed keys (ShortcutControllerKeys), not rebindable.
    MarkGroupKit kit;
    kit.addMarker = makeRowButton(parent, TransportButton::AddMarker, QObject::tr("Add Marker"),
                                  {}, QStringLiteral("M"));
    kit.markIn = makeRowButton(parent, TransportButton::MarkIn, QObject::tr("Mark In"),
                               {}, QStringLiteral("I"));
    kit.markOut = makeRowButton(parent, TransportButton::MarkOut, QObject::tr("Mark Out"),
                                {}, QStringLiteral("O"));
    for (auto* b : {kit.addMarker, kit.markIn, kit.markOut})
        layout->addWidget(b, 0, Qt::AlignVCenter);
    return kit;
}

} // namespace monitorui
} // namespace rt
