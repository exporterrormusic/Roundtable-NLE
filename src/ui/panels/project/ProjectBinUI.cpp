/*
 * ProjectBinUI.cpp - setupUI() and static helpers extracted from ProjectBin.cpp.
 *
 * Contains: Premiere Pro label colors, icon generators, BinItemDelegate,
 * and the full setupUI() method.
 */

#include "panels/project/ProjectBin.h"
#include "PathUtils.h"
#include "Theme.h"
#include "WorkspaceTheme.h"
#include "widgets/MediaDragTreeWidget.h"
#include "widgets/ThumbnailGrid.h"
#include "project/Project.h"
#include "project/Settings.h"
#include "dialogs/InterpretFootageDialog.h"
#include "dialogs/SequenceDialog.h"
#include "command/CommandStack.h"
#include "command/LambdaCommand.h"
#include "timeline/Timeline.h"
#include "playback/MediaPool.h"

#include <QColorDialog>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHash>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QProcess>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTreeWidgetItem>
#include <QTreeWidgetItemIterator>
#include <QUrl>
#include <QVBoxLayout>

#include <spdlog/spdlog.h>

#include <cmath>

#include "panels/project/ProjectBinInternal.h"

namespace rt {

void ProjectBin::requestDeleteItemById(uint64_t itemId)
{
    if (!itemId || !m_grid) return;

    // The tree row carries the same per-instance ID as the thumbnail. Select
    // that exact row before using the unified delete handler, which supplies
    // undo and timeline-reference propagation. A path lookup is ambiguous
    // when the user intentionally imported the same source more than once.
    QTreeWidgetItem* exactItem = nullptr;
    if (m_listWidget) {
        QTreeWidgetItemIterator it(m_listWidget);
        while (*it) {
            if ((*it)->data(0, kBinItemIdRole).toULongLong() == itemId) {
                exactItem = *it;
                break;
            }
            ++it;
        }
    }

    if (exactItem && m_project) {
        m_listWidget->clearSelection();
        exactItem->setSelected(true);
        m_listWidget->setCurrentItem(exactItem);
        QKeyEvent ev(QEvent::KeyPress, Qt::Key_Delete, Qt::NoModifier);
        eventFilter(m_listWidget, &ev);
        return;
    }

    // Project-less bins are used by focused widget tests and lightweight
    // embedding. They have no timeline state to propagate.
    if (removeItemById(itemId))
        syncListView();
}

// -----------------------------------------------------------------------------
//  Project list presentation. The model and its drag icons stay unchanged.
// -----------------------------------------------------------------------------

namespace {
class ProjectBinTree final : public MediaDragTreeWidget
{
public:
    explicit ProjectBinTree(QWidget* parent) : MediaDragTreeWidget(parent)
    {
        // Remember custom widths even if the user then hides the column.
        connect(header(), &QHeaderView::sectionResized, this, [this](int column, int, int width) {
            if (!m_compact || !width) return;
            if (column == 1 && width != kCompactTypeWidth) m_typeAdjusted = false;
            if (column == 2 && width != kCompactDurationWidth) m_durationAdjusted = false;
        });
    }

    bool compact() const { return m_compact; }

    void setCompact(bool active)
    {
        m_compact = active;
        setAlternatingRowColors(!active);
        // Widen the default Type and Duration columns only. A custom width
        // (including a resize made in Dual Monitors) belongs to the user.
        auto adjustDefault = [this, active](int column, int standard, int dual, bool& changed) {
            if (active) {
                changed = columnWidth(column) == standard;
                if (changed) setColumnWidth(column, dual);
            } else if (changed && (columnWidth(column) == dual || isColumnHidden(column))) {
                setColumnWidth(column, standard);
            }
        };
        adjustDefault(1, 60, kCompactTypeWidth, m_typeAdjusted);
        adjustDefault(2, 70, kCompactDurationWidth, m_durationAdjusted);
    }

protected:
    void drawRow(QPainter* p, const QStyleOptionViewItem& opt, const QModelIndex& idx) const override
    {
        MediaDragTreeWidget::drawRow(p, opt, idx);
        if (m_compact)
            p->fillRect(0, opt.rect.bottom(), viewport()->width(), 1, QColor(16, 16, 16));
    }

private:
    static constexpr int kCompactTypeWidth = 62;
    static constexpr int kCompactDurationWidth = 82;
    bool m_compact{false};
    bool m_typeAdjusted{false};
    bool m_durationAdjusted{false};
};

class BinItemDelegate : public QStyledItemDelegate
{
public:
    explicit BinItemDelegate(ProjectBinTree* tree, QTreeWidgetItem** dropTarget, QObject* parent = nullptr)
        : QStyledItemDelegate(parent), m_tree(tree), m_dropTarget(dropTarget) {}

    void initStyleOption(QStyleOptionViewItem* opt, const QModelIndex& idx) const override
    {
        QStyledItemDelegate::initStyleOption(opt, idx);
        if (!m_tree->compact() || idx.column() != 0) return;
        const QColor label = idx.data(Qt::UserRole + 10).value<QColor>();
        const QString type = idx.data(Qt::UserRole + 2).toBool() ? QStringLiteral("Bin")
            : idx.siblingAtColumn(1).data().toString();
        const QString key = type + label.name(QColor::HexArgb);
        if (!m_icons.contains(key)) {
            QPixmap icon(60, 32);
            icon.setDevicePixelRatio(2);
            icon.fill(Qt::transparent);
            QPainter p(&icon);
            if (label.isValid()) p.fillRect(0, 3, 10, 10, label);
            p.translate(14, 0);
            p.setRenderHint(QPainter::Antialiasing);
            const QColor gray(172,172,172);
            p.setPen(QPen(gray, 1.15, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            if (type == "Bin") {
                p.setPen(Qt::NoPen);
                p.setBrush(gray);
                p.drawPolygon(QPolygon{{1,3},{6,3},{8,5},{15,5},{15,13},{1,13}});
            } else if (type == "Audio") {
                constexpr int bars[] = {2,4,3,6,2,4,1};
                for (int i = 0; i < 7; ++i)
                    p.drawLine(2+i*2,8-bars[i],2+i*2,8+bars[i]);
            } else if (type == "Sequence") {
                p.drawRect(1,3,14,10);
                p.drawLine(1,8,15,8);
                p.drawLine(6,3,6,8);
                p.drawLine(10,8,10,13);
            } else if (type == "Image") {
                p.drawRect(1,3,14,10);
                p.drawPolyline(QPolygon{{1,12},{6,7},{10,11},{12,9},{15,12}});
                p.drawEllipse(QPointF(11,6),0.7,0.7);
            } else if (type == "Video") {
                p.drawRect(1,3,14,10);
                for (int x : {4,8,12}) {
                    p.drawLine(x,3,x,5);
                    p.drawLine(x,11,x,13);
                }
            } else {
                opt->icon.paint(&p, QRect(0,0,16,16));
            }
            p.end();
            QIcon glyph(icon);
            glyph.addPixmap(icon, QIcon::Selected);
            if (m_icons.size() >= 128) m_icons.clear();
            m_icons.insert(key, glyph);
        }
        opt->icon = m_icons.value(key);
        opt->decorationSize = QSize(30,16);
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override
    {
        if (m_tree->compact()) {
            QStyledItemDelegate::paint(painter, option, index);
            if (m_dropTarget && *m_dropTarget && m_tree->itemFromIndex(index) == *m_dropTarget) {
                painter->fillRect(option.rect, QColor(104,185,255,50));
                painter->fillRect(option.rect.left(), option.rect.bottom()-1, option.rect.width(),
                                  1, QColor(104,185,255));
            }
            return;
        }
        // Draw drop-target highlight for the entire row of the hovered bin
        if (m_dropTarget && *m_dropTarget && m_tree) {
            auto* hovered = *m_dropTarget;
            auto* item = m_tree->itemFromIndex(index);
            if (item == hovered) {
                painter->save();
                painter->setPen(Qt::NoPen);
                QColor hl = Theme::colors().accent;
                hl.setAlpha(50);
                painter->fillRect(option.rect, hl);
                // Draw accent border on left + right of name column
                if (index.column() == 0) {
                    painter->setPen(QPen(Theme::colors().accent, 2));
                    painter->drawRect(option.rect.adjusted(0, 0, 0, -1));
                }
                painter->restore();
            }
        }

        // Only draw label bar in the Name column (column 0)
        if (index.column() == 0) {
            QColor labelCol = index.data(Qt::UserRole + 10).value<QColor>();
            if (labelCol.isValid()) {
                painter->save();
                painter->setPen(Qt::NoPen);
                painter->setBrush(labelCol);
                QRect bar(option.rect.left(), option.rect.top(),
                          4, option.rect.height());
                painter->drawRect(bar);
                painter->restore();
            }
        }
        // Shift drawing right to leave room for the color bar
        QStyleOptionViewItem shifted = option;
        if (index.column() == 0) {
            shifted.rect.setLeft(shifted.rect.left() + 6);
        }
        QStyledItemDelegate::paint(painter, shifted, index);
    }

    QSize sizeHint(const QStyleOptionViewItem& option,
                   const QModelIndex& index) const override
    {
        QSize s = QStyledItemDelegate::sizeHint(option, index);
        s.setHeight(m_tree->compact() ? 24 : std::max(s.height(), 22));
        return s;
    }

private:
    ProjectBinTree* m_tree{nullptr};
    mutable QHash<QString, QIcon> m_icons;
    QTreeWidgetItem** m_dropTarget{nullptr};
};
} // namespace

// -----------------------------------------------------------------------------
//  Construction
// -----------------------------------------------------------------------------

ProjectBin::ProjectBin(QWidget* parent)
    : QWidget(parent)
{
    setupUI();
}

ProjectBin::~ProjectBin()
{
    m_destroying.store(true, std::memory_order_release);
    setMediaPool(nullptr);
}

// -----------------------------------------------------------------------------
//  UI Setup (Premiere Pro style)
// -----------------------------------------------------------------------------

namespace {
enum class BinGlyph { List, Grid, Sort, Folder, Plus, Sequence, Delete, Search };

QIcon binIcon(BinGlyph icon)
{
    QPixmap image(36, 36);
    image.setDevicePixelRatio(2);
    image.fill(Qt::transparent);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(QPen(WorkspaceTheme::colors(true).textSecondary, 1.3, Qt::SolidLine,
                  Qt::RoundCap, Qt::RoundJoin));
    switch (icon) {
    case BinGlyph::List:
        for (int y : {4, 9, 14}) {
            p.drawLine(2, y, 4, y);
            p.drawLine(7, y, 16, y);
        }
        break;
    case BinGlyph::Grid:
        for (int x : {3, 10})
            for (int y : {3, 10}) p.drawRect(x, y, 5, 5);
        break;
    case BinGlyph::Sort:
        for (int i = 0; i < 3; ++i) p.drawLine(2, 5 + 4*i, 16 - 4*i, 5 + 4*i);
        break;
    case BinGlyph::Folder:
        p.drawPolygon(QPolygon{{2, 4}, {7, 4}, {9, 6}, {16, 6}, {16, 14}, {2, 14}});
        p.drawLine(2, 8, 16, 8);
        break;
    case BinGlyph::Plus:
        p.drawLine(9, 3, 9, 15);
        p.drawLine(3, 9, 15, 9);
        break;
    case BinGlyph::Sequence:
        p.drawRect(2, 3, 14, 12);
        p.drawLine(2, 9, 16, 9);
        p.drawLine(7, 3, 7, 9);
        p.drawLine(11, 9, 11, 15);
        break;
    case BinGlyph::Delete:
        p.drawRect(5, 6, 8, 9);
        p.drawLine(3, 4, 15, 4);
        p.drawLine(7, 2, 11, 2);
        p.drawLine(9, 8, 9, 13);
        break;
    case BinGlyph::Search:
        p.drawEllipse(QRectF(3, 3, 8.5, 8.5));
        p.drawLine(11, 11, 15, 15);
        break;
    }
    p.end();
    return QIcon(image);
}
} // namespace

void ProjectBin::setDualMonitorAppearance(bool active)
{
    auto* tree = static_cast<ProjectBinTree*>(m_listWidget);
    if (tree->compact() == active) return;
    tree->setCompact(active);
    auto* searchBar = m_searchField->parentWidget();
    searchBar->setFixedHeight(active ? 36 : 28);
    const auto& metrics = Theme::metrics();
    const int dx = active ? 8 : metrics.spacingXs;
    const int dy = active ? 6 : metrics.spacingXxs;
    searchBar->layout()->setContentsMargins(dx, dy, dx, dy);
    WorkspaceTheme::toggleRules(searchBar, active, QStringLiteral(
        "QWidget#BinSearchBar { background: #1e1e1e; border: none; }"));
    m_searchField->setFixedHeight(active ? 24 : 22);
    m_searchField->setMaximumWidth(active ? 200 : QWIDGETSIZE_MAX);
    m_searchField->setPlaceholderText(active ? tr("Search project") : QStringLiteral("\U0001F50D Search..."));
    if (active) {
        auto* search = m_searchField->addAction(binIcon(BinGlyph::Search), QLineEdit::LeadingPosition);
        search->setObjectName("BinSearchGlyph");
        search->setEnabled(false);
    } else {
        delete m_searchField->findChild<QAction*>("BinSearchGlyph");
    }
    WorkspaceTheme::toggleRules(m_searchField, active, QStringLiteral(
        "QLineEdit { background: #0e0e0e; color: #b4b4b4; font-size: 12px; border-radius: 2px;"
        " padding: 0px 3px; border: 1px solid #383838; }"
        "QLineEdit:focus { border-color: #68b9ff; }"));
    // Show the root tab again as soon as a folder opens in a second tab.
    m_binTabBar->setAutoHide(active);
    WorkspaceTheme::toggleRules(m_listWidget, active, QStringLiteral(
        "QTreeWidget { background: #1e1e1e; alternate-background-color: #1e1e1e; border: none;"
        " color: #b4b4b4; font-size: 12px; font-weight: 400; show-decoration-selected: 1;"
        " selection-background-color: #494949; selection-color: #eeeeee; }"
        "QTreeWidget::item { height: 24px; padding: 0 3px; border: none; border-radius: 0px; }"
        "QTreeWidget::item:hover { background: #303030; }"
        "QTreeWidget::item:selected, QTreeWidget::item:selected:!active,"
        "QTreeWidget::item:selected:hover { background: #494949; color: #eeeeee;"
        " border: none; border-radius: 0px; }"
        "QHeaderView, QHeaderView::section { background: #1e1e1e; color: #b4b4b4;"
        " font-size: 12px; font-weight: 400; border: none; }"
        "QHeaderView::section { padding: 4px 5px; border-bottom: 1px solid #101010; }"));
    auto* bottom = m_importBtn->parentWidget();
    bottom->setFixedHeight(active ? 33 : 26);
    WorkspaceTheme::toggleRules(bottom, active, QStringLiteral(
        "QWidget#BinActions { background: #1e1e1e; border-top: 1px solid #101010; }"));
    WorkspaceTheme::toggleRules(m_statusLabel, active, QStringLiteral(
        "QLabel { color: #b4b4b4; font-size: 11px; }"));
    m_zoomSlider->setFixedWidth(active ? 82 : 120);
    WorkspaceTheme::toggleRules(m_zoomSlider, active, QStringLiteral(
        "QSlider::groove:horizontal { background: #555555; height: 2px; }"
        "QSlider::handle:horizontal { background: #b4b4b4; width: 8px; margin: -3px 0; border-radius: 4px; }"));
    emit workspaceAppearanceChanged(active);
}

void ProjectBin::setupUI()
{
    setAcceptDrops(true);
    const auto& m = Theme::metrics();
    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    // Common button style for toolbar/bottom bar
    QString smallBtnStyle = QStringLiteral(
        "QToolButton { background: transparent; border: none; color: %1; "
        "font-size: %6px; padding: 2px; border-radius: 3px; }"
        "QToolButton:hover { background: %2; color: %3; }"
        "QToolButton:checked { background: %4; color: %5; }")
        .arg(Theme::hex(Theme::colors().textTertiary))
        .arg(Theme::hex(Theme::colors().controlBgHover))
        .arg(Theme::hex(Theme::colors().textPrimary))
        .arg(Theme::hex(Theme::colors().accentSubtle))
        .arg(Theme::hex(Theme::colors().textBright))
        .arg(Theme::typography().sizeXs);

    // -- Top toolbar (search + filter icon) -----------------------------
    auto* toolbar = new QWidget(this);
    toolbar->setObjectName(QStringLiteral("BinSearchBar"));
    toolbar->setFixedHeight(28);
    toolbar->setStyleSheet(QStringLiteral(
        "QWidget { background: %1; border-bottom: 1px solid %2; }")
        .arg(Theme::hex(Theme::colors().surface2))
        .arg(Theme::hex(Theme::colors().border)));
    auto* toolbarLayout = new QHBoxLayout(toolbar);
    toolbarLayout->setContentsMargins(m.spacingXs, m.spacingXxs, m.spacingXs, m.spacingXxs);
    toolbarLayout->setSpacing(m.spacingXs);

    // Search field
    m_searchField = new QLineEdit(toolbar);
    m_searchField->setPlaceholderText(QStringLiteral("\U0001F50D Search..."));
    m_searchField->setClearButtonEnabled(true);
    m_searchField->setFixedHeight(22);
    m_searchField->setStyleSheet(QStringLiteral(
        "QLineEdit { background: %1; border: 1px solid %2; border-radius: 3px; "
        "color: %3; font-size: %5px; padding: 0 4px; }"
        "QLineEdit:focus { border: 1px solid %4; }")
        .arg(Theme::hex(Theme::colors().inputBg))
        .arg(Theme::hex(Theme::colors().controlBorder))
        .arg(Theme::hex(Theme::colors().textPrimary))
        .arg(Theme::hex(Theme::colors().controlBorderFocus))
        .arg(Theme::typography().sizeXs));
    m_searchField->setFocusPolicy(Qt::ClickFocus);
    m_searchField->installEventFilter(this);
    connect(m_searchField, &QLineEdit::textChanged,
            this, &ProjectBin::onSearchChanged);
    toolbarLayout->addWidget(m_searchField, 1);
    toolbarLayout->addStretch(0);

    mainLayout->addWidget(toolbar);
    mainLayout->addSpacing(2);  // Padding between search bar and bin tab bar

    // -- Bin tab bar (Premiere Pro style: double-click bin → new tab) ----
    m_binTabBar = new QTabBar(this);
    m_binTabBar->setExpanding(false);
    m_binTabBar->setTabsClosable(true);
    m_binTabBar->setMovable(false);
    m_binTabBar->setDrawBase(false);
    m_binTabBar->setFixedHeight(24);
    m_binTabBar->setStyleSheet(QStringLiteral(
        "QTabBar { background: %1; border-bottom: 1px solid %2; }"
        "QTabBar::tab { background: %1; color: %3; border: none; "
        "border-right: 1px solid %2; padding: 2px 10px; font-size: %8px; min-width: 60px; }"
        "QTabBar::tab:selected { background: %4; color: %5; }"
        "QTabBar::tab:hover { background: %6; }"
        "QTabBar::close-button { image: none; width: 10px; height: 10px; "
        "subcontrol-position: right; padding: 2px; }"
        "QTabBar::close-button:hover { background: %7; border-radius: 2px; }")
        .arg(Theme::hex(Theme::colors().surface1))
        .arg(Theme::hex(Theme::colors().border))
        .arg(Theme::hex(Theme::colors().textSecondary))
        .arg(Theme::hex(Theme::colors().surface0))
        .arg(Theme::hex(Theme::colors().textPrimary))
        .arg(Theme::hex(Theme::colors().surface2))
        .arg(Theme::hex(Theme::colors().controlBgHover))
        .arg(Theme::typography().sizeXxs));
    // Root "Project" tab — not closeable
    m_binTabBar->addTab("Project");
    m_binTabPaths.append(QStringList{});  // empty path = root
    m_binTabViewModes.append(true);       // root tab defaults to list view
    m_binTabBar->setTabButton(0, QTabBar::RightSide, nullptr);
    connect(m_binTabBar, &QTabBar::currentChanged,
            this, &ProjectBin::onBinTabChanged);
    connect(m_binTabBar, &QTabBar::tabCloseRequested,
            this, &ProjectBin::onBinTabCloseRequested);
    mainLayout->addWidget(m_binTabBar);

    // -- List view (Premiere default: columns) ---------------------------
    auto* binTree = new ProjectBinTree(this);
    m_listWidget = binTree;
    m_listWidget->setHeaderLabels({"Name", "Type", "Duration", "Frame Rate", "Resolution", "Sample Rate"});
    m_listWidget->setRootIsDecorated(true);   // Show tree expanders for bins
    m_listWidget->setAlternatingRowColors(true);
    m_listWidget->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_listWidget->setSortingEnabled(true);
    m_listWidget->sortByColumn(0, Qt::AscendingOrder);
    m_listWidget->setDragEnabled(false);  // We handle drag manually in mouse events
    m_listWidget->setAcceptDrops(true);
    m_listWidget->viewport()->setAcceptDrops(true);
    m_listWidget->setDropIndicatorShown(true);
    m_listWidget->setDragDropMode(QAbstractItemView::DropOnly);  // Manual drag start; allow drops
    m_listWidget->setDefaultDropAction(Qt::MoveAction);
    m_listWidget->setAutoExpandDelay(600);  // Hover 600ms during drag to expand a bin
    m_listWidget->setContextMenuPolicy(Qt::CustomContextMenu);
    m_listWidget->setEditTriggers(QAbstractItemView::SelectedClicked);
    // Force selection to remain visible even when the widget loses focus
    // (e.g. during a drag operation).  Without :selected:!active the
    // system palette may hide the selection highlight entirely.
    //
    // Also set the palette Inactive/Highlight to the same accent colour
    // so that QStyledItemDelegate::paint() uses it when State_Active is
    // not set (which happens during Windows OLE drag when the window
    // temporarily loses activation).
    {
        QPalette pal = m_listWidget->palette();
        const QColor accent = Theme::colors().accent;
        pal.setBrush(QPalette::Inactive, QPalette::Highlight, accent);
        pal.setBrush(QPalette::Inactive, QPalette::HighlightedText, Theme::colors().textBright);
        m_listWidget->setPalette(pal);
    }
    m_listWidget->setStyleSheet(QStringLiteral(
        "QTreeWidget { background: %1; color: %2; border: none; "
        "font-size: %10px; alternate-background-color: %3; "
        "show-decoration-selected: 1; }"
        "QTreeWidget::item { padding: 2px 4px; height: 22px; }"
        "QTreeWidget::item:selected { background: %4; }"
        "QTreeWidget::item:selected:!active { background: %4; }"
        "QTreeWidget::item:selected:hover { background: %4; }"
        "QTreeWidget::item:hover { background: %5; }"
        "QHeaderView::section { background: %6; color: %7; border: none; "
        "border-right: 1px solid %8; padding: 3px 6px; font-size: %11px; font-weight: bold; }"
        "QTreeWidget { selection-background-color: %4; }"
        "QRubberBand { background: %9; border: 1px solid %4; }")
        .arg(Theme::hex(Theme::colors().surface0))
        .arg(Theme::hex(Theme::colors().textPrimary))
        .arg(Theme::hex(Theme::colors().alternateBase))
        .arg(Theme::hex(Theme::colors().accent))
        .arg(Theme::hex(Theme::colors().surface2))
        .arg(Theme::hex(Theme::colors().surface1))
        .arg(Theme::hex(Theme::colors().textSecondary))
        .arg(Theme::hex(Theme::colors().border))
        .arg(Theme::rgba(Theme::colors().accent, 60))
        .arg(Theme::typography().sizeXs)
        .arg(Theme::typography().sizeXxs));
    m_listWidget->header()->setSectionResizeMode(QHeaderView::Interactive);
    m_listWidget->header()->setStretchLastSection(true);
    m_listWidget->setColumnWidth(0, 200);  // Name
    m_listWidget->setColumnWidth(1, 60);   // Type
    m_listWidget->setColumnWidth(2, 70);   // Duration
    m_listWidget->setColumnWidth(3, 75);   // Frame Rate
    m_listWidget->setColumnWidth(4, 80);   // Resolution
    m_listWidget->setColumnWidth(5, 85);   // Sample Rate
    m_listWidget->header()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_listWidget->setItemDelegate(new BinItemDelegate(binTree, &m_dropHighlightItem, m_listWidget));
    m_listWidget->viewport()->setMouseTracking(true);  // Enable hover-scrub
    m_listWidget->installEventFilter(this);
    m_listWidget->viewport()->installEventFilter(this);

    // ── Header right-click: toggle column visibility (Premiere Pro style) ──
    m_listWidget->header()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_listWidget->header(), &QHeaderView::customContextMenuRequested,
            this, [this](const QPoint& pos) {
        QMenu menu(m_listWidget);
        auto* header = m_listWidget->header();
        for (int col = 0; col < m_listWidget->columnCount(); ++col) {
            QString label = m_listWidget->headerItem()->text(col);
            auto* action = menu.addAction(label);
            action->setCheckable(true);
            action->setChecked(!header->isSectionHidden(col));
            // Don't allow hiding the Name column
            if (col == 0) {
                action->setEnabled(false);
            }
            connect(action, &QAction::toggled, this, [header, col](bool visible) {
                header->setSectionHidden(col, !visible);
            });
        }
        menu.exec(header->mapToGlobal(pos));
    });

    connect(m_listWidget, &QTreeWidget::itemDoubleClicked,
            this, &ProjectBin::onListItemDoubleClicked);

    // These persistent edits do not always go through the command stack.
    // Rebuilds and folder restoration block signals on the tree.
    auto folderToggled = [this](QTreeWidgetItem* item) {
        if (m_project && item->data(0, Qt::UserRole + 2).toBool())
            m_project->setModified(true);
    };
    connect(m_listWidget, &QTreeWidget::itemExpanded, this, folderToggled);
    connect(m_listWidget, &QTreeWidget::itemCollapsed, this, folderToggled);

    // Handle rename completion — update underlying data when Name column is edited
    connect(m_listWidget, &QTreeWidget::itemChanged,
            this, [this](QTreeWidgetItem* item, int column) {
        if (column != 0) return;
        QString newName = item->text(0).trimmed();

        // Sequence rename
        if (item->data(0, Qt::UserRole + 3).toBool()) {
            size_t seqIdx = item->data(0, Qt::UserRole + 4).toULongLong();
            if (!renameSequence(seqIdx, newName) && m_project) {
                const QSignalBlocker block(m_listWidget);
                if (auto* target = m_project->sequence(seqIdx))
                    item->setText(0, QString::fromStdString(target->name()));
            }
            return;
        }
        if (newName.isEmpty()) return;

        // Bin rename — just the tree item text (already updated)
        if (item->data(0, Qt::UserRole + 2).toBool()) {
            if (m_project) m_project->setModified(true);
            return;
        }

        // Media item rename — update displayName on the matching grid
        // item. Match by per-instance itemId so renaming one duplicate
        // doesn't rename its siblings that share the same source file.
        QString filePath = item->data(0, Qt::UserRole).toString();
        const uint64_t itemId = item->data(0, kBinItemIdRole).toULongLong();
        if (!filePath.isEmpty()) {
            auto& items = m_grid->mutableItems();
            bool done = false;
            if (itemId) {
                for (auto& gi : items) {
                    if (gi.itemId == itemId) {
                        if (m_project && gi.displayName != newName) m_project->setModified(true);
                        gi.displayName = newName;
                        done = true;
                        break;
                    }
                }
            }
            if (!done) {
                for (auto& gi : items) {
                    if (QString::fromStdString(pathToUtf8(gi.filePath)) == filePath) {
                        if (m_project && gi.displayName != newName) m_project->setModified(true);
                        gi.displayName = newName;
                        break;
                    }
                }
            }
        }
    });

    // A menu, a settings dialog and undo history can all outlive the
    // sequence's original slot. Fail closed if this slot is now a sibling.
    auto sequenceTarget = [this](size_t index) {
        const auto* sequence = m_project ? m_project->sequence(index) : nullptr;
        return [bin = QPointer<ProjectBin>(this), project = m_project,
                index, id = sequence ? sequence->id() : 0]() -> Timeline* {
            if (!bin || !project || bin->m_project != project || !id) return nullptr;
            auto* target = project->sequence(index);
            return target && target->id() == id ? target : nullptr;
        };
    };
    auto addSequenceSettings = [this](QMenu& menu, auto target) {
        menu.addAction("Sequence Settings...", this, [this, target]() {
            auto* sequence = target();
            if (!sequence) return;
            const auto oldRes = sequence->settings().resolution();
            const auto oldFps = sequence->settings().frameRate();
            const auto oldName = QString::fromStdString(sequence->name());
            SequenceDialog dlg(this);
            dlg.setWindowTitle(tr("Sequence Settings"));
            dlg.setAcceptButtonText(tr("Save Settings"));
            dlg.setMediaProperties(oldRes.width, oldRes.height, oldFps);
            dlg.setSequenceName(oldName);
            if (dlg.exec() != QDialog::Accepted || !target()) return;
            const auto newRes = Resolution{dlg.width(), dlg.height()};
            const auto newFps = dlg.frameRate();
            const auto newName = dlg.sequenceName();
            if (newRes == oldRes && newFps == oldFps && newName == oldName) return;
            auto apply = [this, target](const Resolution& res, double fps, const QString& name) {
                auto* seq = target();
                if (!seq) return;
                const auto from = seq->settings().resolution();
                if (from != res && from.width > 0 && from.height > 0)
                    scaleClipsToResolution(seq, from, res);
                seq->settings().setResolution(res);
                seq->settings().setFrameRate(fps);
                seq->setName(name.toStdString());
                m_project->setModified(true);
                refreshSequences();
                emit sequenceSettingsChanged();
            };
            if (m_commandStack) {
                m_commandStack->execute(std::make_unique<LambdaCommand>("Sequence Settings",
                    [apply, newRes, newFps, newName] { apply(newRes, newFps, newName); },
                    [apply, oldRes, oldFps, oldName] { apply(oldRes, oldFps, oldName); }));
            } else {
                apply(newRes, newFps, newName);
            }
        });
    };

    auto addSequenceActions = [this, addSequenceSettings](QMenu& menu, auto target, size_t seqIdx) {
        addSequenceSettings(menu, target);
        menu.addAction("Copy", this, [this, target, seqIdx]() {
            if (target()) copySequence(seqIdx);
        });
        menu.addAction("Duplicate Sequence", this, [this, target, seqIdx]() {
            if (target()) duplicateSequence(seqIdx);
        });
        if (target() && seqIdx != m_project->activeSequenceIndex()) {
            menu.addAction("Nest in Active Sequence", this, [this, target, seqIdx]() {
                if (const auto* seq = target())
                    emit nestSequenceRequested(seqIdx, QString::fromStdString(seq->name()));
            });
        }
        menu.addAction("Delete Sequence", this, [this, target, seqIdx]() {
            if (target()) deleteSequence(seqIdx);
        });
    };

    connect(m_listWidget, &QTreeWidget::customContextMenuRequested,
            this, [this, sequenceTarget, addSequenceActions](const QPoint& pos) {
        QMenu menu(this);
        menu.setStyleSheet(QStringLiteral(
            "QMenu { background: %1; color: %2; border: 1px solid %3; }"
            "QMenu::item:selected { background: %4; }")
            .arg(Theme::hex(Theme::colors().surface2))
            .arg(Theme::hex(Theme::colors().textPrimary))
            .arg(Theme::hex(Theme::colors().border))
            .arg(Theme::hex(Theme::colors().accent)));

        auto* selected = m_listWidget->itemAt(pos);

        if (!selected) {
            // ── Empty-area context menu (no item under cursor) ─────
            menu.addAction("Import Media...", this, &ProjectBin::importFiles);
            menu.addAction("New Bin", this, &ProjectBin::createNewBin);
            menu.addSeparator();
            QMenu* newItemMenu = menu.addMenu("New Item");
            newItemMenu->setStyleSheet(QStringLiteral(
                "QMenu { background: %1; color: %2; border: 1px solid %3; }"
                "QMenu::item:selected { background: %4; }")
                .arg(Theme::hex(Theme::colors().surface2))
                .arg(Theme::hex(Theme::colors().textPrimary))
                .arg(Theme::hex(Theme::colors().border))
                .arg(Theme::hex(Theme::colors().accent)));
            {
                auto* act = newItemMenu->addAction("Sequence");
                QObject::connect(act, &QAction::triggered, this, [this]() {
                    createNewSequence();
                });
            }
            {
                auto* act = newItemMenu->addAction("Bars and Tone...");
                QObject::connect(act, &QAction::triggered, this, [this]() {
                    createBarsAndTone();
                });
            }
            {
                auto* act = newItemMenu->addAction("Color Matte...");
                QObject::connect(act, &QAction::triggered, this, [this]() {
                    createColorMatte();
                });
            }
            {
                auto* act = newItemMenu->addAction("Adjustment Layer...");
                QObject::connect(act, &QAction::triggered, this, [this]() {
                    createAdjustmentLayer();
                });
            }
            if (hasClipboard()) {
                menu.addSeparator();
                menu.addAction("Paste", this, [this]() { pasteClipboard(); });
            }
        } else {
            // ── Item-specific context menu ──────────────────────────
            bool isSequence = selected->data(0, Qt::UserRole + 3).toBool();
            bool isBin = selected->data(0, Qt::UserRole + 2).toBool();

            if (isSequence) {
                const size_t seqIdx = selected->data(0, Qt::UserRole + 4).toULongLong();
                const auto target = sequenceTarget(seqIdx);
                const QPersistentModelIndex row(m_listWidget->indexFromItem(selected));
                menu.addAction("Rename", this, [this, row, target]() {
                    if (row.isValid() && target()) m_listWidget->edit(row);
                });
                menu.addSeparator();
                addSequenceActions(menu, target, seqIdx);
            } else if (isBin) {
                    menu.addAction("Rename", this, [this, selected]() {
                        m_listWidget->editItem(selected, 0);
                    });
                    menu.addSeparator();
                    menu.addAction("Delete Bin", this, [this, selected]() {
                        int idx = m_listWidget->indexOfTopLevelItem(selected);
                        if (idx >= 0) {
                            delete m_listWidget->takeTopLevelItem(idx);
                        } else if (auto* parent = selected->parent()) {
                            int ci = parent->indexOfChild(selected);
                            if (ci >= 0) delete parent->takeChild(ci);
                        }
                        syncListView();
                    });
                } else {
                    menu.addAction("Rename", this, [this, selected]() {
                        m_listWidget->editItem(selected, 0);
                    });
                    menu.addSeparator();
                    menu.addAction("Re-link Media...", this, [this, selected]() {
                        replaceMedia(selected);
                    });
                    menu.addSeparator();
                    menu.addAction("Copy", this, [this, selected]() {
                        m_listWidget->setCurrentItem(selected);
                        copySelection();
                    });
                    menu.addAction("Duplicate", this, [this, selected]() {
                        m_listWidget->setCurrentItem(selected);
                        duplicateSelection();
                    });
                    menu.addSeparator();
                    menu.addAction("Reveal in Explorer", this, [selected]() {
                        const QString fp =
                            selected->data(0, Qt::UserRole).toString();
                        if (fp.isEmpty()) return;
                        QFileInfo info(QFileInfo(fp).absoluteFilePath());
                        if (info.exists()) {
                            // explorer.exe has non-standard argument parsing;
                            // the Qt arg-list overload quotes each token and
                            // breaks "/select,". Pass the exact native command
                            // line instead so the file is highlighted.
                            const QString native = QDir::toNativeSeparators(
                                info.canonicalFilePath());
                            QProcess proc;
                            proc.setProgram(QStringLiteral("explorer.exe"));
                            proc.setNativeArguments(
                                QStringLiteral("/select,\"") + native +
                                QStringLiteral("\""));
                            proc.startDetached();
                        } else {
                            // File gone — open its containing folder if we can.
                            const QString dir = info.absolutePath();
                            if (QFileInfo::exists(dir))
                                QDesktopServices::openUrl(
                                    QUrl::fromLocalFile(dir));
                        }
                    });
                    menu.addAction("Remove", this, [this, selected]() {
                        // Route through the unified delete path so it is
                        // undoable and, for color mattes, also removes the
                        // file from disk (and restores it on undo).
                        m_listWidget->clearSelection();
                        selected->setSelected(true);
                        m_listWidget->setCurrentItem(selected);
                        QKeyEvent ev(QEvent::KeyPress, Qt::Key_Delete,
                                     Qt::NoModifier);
                        eventFilter(m_listWidget, &ev);
                    });

                    // -- Label Color submenu -----------------------------
                    QMenu* colorMenu = menu.addMenu("Label Color");
                    struct LabelColor { const char* name; uint32_t rgba; };
                    static const LabelColor kLabelColors[] = {
                        {"Default",     0xFF888888},
                        {"Violet",      0xFF9966CC},
                        {"Cerulean",    0xFF4A90D9},
                        {"Forest",      0xFF4A9B4A},
                        {"Rose",        0xFFCC6699},
                        {"Mango",       0xFFCC9933},
                        {"Lavender",    0xFFBB88DD},
                        {"Caribbean",   0xFF33CCAA},
                        {"Iris",        0xFF6666CC},
                        {"Custom...",   0x00000000},
                    };
                    QString filePath = selected->data(0, Qt::UserRole).toString();
                    const uint64_t labelItemId =
                        selected->data(0, kBinItemIdRole).toULongLong();
                    for (const auto& lc : kLabelColors) {
                        QAction* a = colorMenu->addAction(lc.name);
                        if (lc.rgba != 0x00000000) {
                            QPixmap px(12, 12);
                            px.fill(QColor::fromRgba(lc.rgba));
                            a->setIcon(QIcon(px));
                        }
                        uint32_t rgba = lc.rgba;
                        connect(a, &QAction::triggered, this,
                                [this, filePath, labelItemId, rgba]() {
                            uint32_t finalColor = rgba;
                            if (rgba == 0x00000000) {
                                QColor picked = QColorDialog::getColor(Qt::white, this, "Label Color");
                                if (!picked.isValid()) return;
                                finalColor = picked.rgba();
                            }
                            // Apply to the matching grid item — by per-instance
                            // itemId so duplicates colour independently.
                            auto& items = m_grid->mutableItems();
                            int target = -1;
                            if (labelItemId) {
                                for (size_t i = 0; i < items.size(); ++i)
                                    if (items[i].itemId == labelItemId) {
                                        target = static_cast<int>(i); break;
                                    }
                            }
                            if (target < 0) {
                                for (size_t i = 0; i < items.size(); ++i)
                                    if (QString::fromStdString(pathToUtf8(items[i].filePath)) == filePath) {
                                        target = static_cast<int>(i); break;
                                    }
                            }
                            if (target >= 0)
                                m_grid->setItemLabelColor(target, finalColor);
                            syncListView();
                        });
                    }

                    // -- Interpret Footage --------------------------------
                    menu.addSeparator();
                    menu.addAction("Interpret Footage...", this, [this, selected]() {
                        if (!m_project) return;
                        auto* db = m_project->assets();
                        std::filesystem::path fp(selected->data(0, Qt::UserRole).toString().toStdString());
                        double nativeFps = 30.0;
                        bool isVFR = false;
                        uint64_t mediaHandle = selected->data(0, Qt::UserRole + 1).toULongLong();
                        if (m_pool && mediaHandle) {
                            const auto info = m_pool->getInfo(mediaHandle);
                            if (info) { nativeFps = info->fps; isVFR = info->isVFR; }
                        }
                        AssetEntry* entry = db->findByPath(fp);
                        FootageInterpretation current;
                        if (entry) current = entry->interpretation;
                        InterpretFootageDialog dlg(current, nativeFps, isVFR, this);
                        if (dlg.exec() == QDialog::Accepted && entry) {
                            entry->interpretation = dlg.result();
                        }
                    });
                }
            }
            menu.addSeparator();
        menu.addAction("Auto-Sort into Bins", this, [this]() { ensureDefaultBins(); });
        menu.addAction("Clear All", this, [this]() { clearAll(); syncListView(); });
        menu.exec(m_listWidget->mapToGlobal(pos));
    });

    mainLayout->addWidget(m_listWidget, 1);

    // ── Empty state (shown when bin has no media) ───────────────────────
    m_emptyLabel = new QLabel(tr("Import media to get started.\nDrag files here or click the Import button."), this);
    m_emptyLabel->setAlignment(Qt::AlignCenter);
    m_emptyLabel->setObjectName("EmptyStateLabel");
    m_emptyLabel->setStyleSheet(QStringLiteral(
        "color: %1; font-size: %2px; background: transparent;")
        .arg(Theme::hex(Theme::colors().textTertiary))
        .arg(Theme::typography().sizeXs));
    m_emptyLabel->setVisible(false);
    mainLayout->addWidget(m_emptyLabel, 1);

    // -- Icon view navigation bar (breadcrumb) ---------------------------
    m_iconNavBar = new QWidget(this);
    m_iconNavBar->setFixedHeight(24);
    m_iconNavBar->setStyleSheet(QStringLiteral(
        "QWidget { background: %1; border-bottom: 1px solid %2; }")
        .arg(Theme::hex(Theme::colors().surface1))
        .arg(Theme::hex(Theme::colors().border)));
    auto* navLayout = new QHBoxLayout(m_iconNavBar);
    navLayout->setContentsMargins(4, 0, 4, 0);
    navLayout->setSpacing(4);

    auto* backBtn = new QToolButton(m_iconNavBar);
    backBtn->setText(QStringLiteral("\u2190"));  // ←
    backBtn->setToolTip("Back");
    backBtn->setFixedSize(20, 20);
    backBtn->setStyleSheet(QStringLiteral(
        "QToolButton { background: transparent; border: none; color: %1; font-size: 13px; }"
        "QToolButton:hover { color: %2; }")
        .arg(Theme::hex(Theme::colors().textSecondary))
        .arg(Theme::hex(Theme::colors().textPrimary)));
    connect(backBtn, &QToolButton::clicked, this, [this]() {
        if (!m_iconBinPath.isEmpty()) {
            m_iconBinPath.removeLast();
            // Icon view never flattens the tree (only focusListViewOnBin, in
            // list mode, does), so the tree is already full here — just re-scope.
            // (Rebuilding from the stale m_rootFolderState snapshot would relocate
            // post-snapshot imports to root; rebuilding from the live tree is
            // unnecessary since it's already full.)
            syncIconView();
        }
    });
    navLayout->addWidget(backBtn);

    m_breadcrumbLabel = new QLabel("Project", m_iconNavBar);
    m_breadcrumbLabel->setStyleSheet(QStringLiteral(
        "QLabel { background: transparent; color: %1; font-size: %2px; border: none; }")
        .arg(Theme::hex(Theme::colors().textSecondary))
        .arg(Theme::typography().sizeXs));
    navLayout->addWidget(m_breadcrumbLabel, 1);

    m_iconNavBar->setVisible(false);
    mainLayout->addWidget(m_iconNavBar);

    // -- Thumbnail grid in scroll area (icon view) -----------------------
    m_scrollArea = new QScrollArea(this);
    m_scrollArea->setWidgetResizable(true);
    m_scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scrollArea->setFrameShape(QFrame::NoFrame);
    m_scrollArea->setStyleSheet(QStringLiteral("QScrollArea { background: %1; border: none; }")
        .arg(Theme::hex(Theme::colors().surface0)));

    m_grid = new ThumbnailGrid(this);
    connect(m_grid, &ThumbnailGrid::itemDoubleClicked,
            this, &ProjectBin::onItemDoubleClicked);
    connect(m_grid, &ThumbnailGrid::emptySpaceDoubleClicked,
            this, &ProjectBin::importFiles);
    connect(m_grid, &ThumbnailGrid::itemCountChanged,
            this, [this](int count) {
                m_statusLabel->setText(QString("%1 items").arg(count));
                emit itemCountChanged(count);
            });

    connect(m_grid, &ThumbnailGrid::itemContextMenu,
            this, [this, sequenceTarget, addSequenceActions](int index, const QPoint& globalPos) {
        if (index < 0 || index >= static_cast<int>(m_grid->items().size()))
            return;
        const uint64_t contextItemId = m_grid->items()[index].itemId;
        QMenu menu(this);
        menu.setStyleSheet(QStringLiteral(
            "QMenu { background: %1; color: %2; border: 1px solid %3; }"
            "QMenu::item:selected { background: %4; }")
            .arg(Theme::hex(Theme::colors().surface2))
            .arg(Theme::hex(Theme::colors().textPrimary))
            .arg(Theme::hex(Theme::colors().border))
            .arg(Theme::hex(Theme::colors().accent)));

        QMenu* newItemMenu = menu.addMenu("New Item");
        newItemMenu->setStyleSheet(QStringLiteral(
            "QMenu { background: %1; color: %2; border: 1px solid %3; }"
            "QMenu::item:selected { background: %4; }")
            .arg(Theme::hex(Theme::colors().surface2))
            .arg(Theme::hex(Theme::colors().textPrimary))
            .arg(Theme::hex(Theme::colors().border))
            .arg(Theme::hex(Theme::colors().accent)));
        {
            auto* act = newItemMenu->addAction("Sequence");
            QObject::connect(act, &QAction::triggered, this, [this]() {
                createNewSequence();
            });
        }
        {
            auto* act = newItemMenu->addAction("Bars and Tone...");
            QObject::connect(act, &QAction::triggered, this, [this]() {
                createBarsAndTone();
            });
        }
        {
            auto* act = newItemMenu->addAction("Color Matte...");
            QObject::connect(act, &QAction::triggered, this, [this]() {
                createColorMatte();
            });
        }
        {
            auto* act = newItemMenu->addAction("Adjustment Layer...");
            QObject::connect(act, &QAction::triggered, this, [this]() {
                createAdjustmentLayer();
            });
        }
        menu.addSeparator();

        const auto& icon = m_grid->items()[index];
        if (m_project && icon.sequenceId) {
            for (size_t i = 0; i < m_project->sequenceCount(); ++i) {
                if (m_project->sequence(i)->id() != icon.sequenceId) continue;
                addSequenceActions(menu, sequenceTarget(i), i);
                break;
            }
        } else if (!m_grid->items()[index].isFolder) {
            const auto relinkPath = m_grid->items()[index].filePath;
            const QString relinkName = m_grid->items()[index].displayName.isEmpty()
                ? QString::fromStdString(pathToUtf8(relinkPath.filename()))
                : m_grid->items()[index].displayName;
            menu.addAction("Re-link Media...", this,
                           [this, relinkPath, relinkName]() {
                promptRelinkMedia(relinkPath, relinkName);
            });
            menu.addSeparator();
            menu.addAction("Remove", this, [this, contextItemId]() {
                requestDeleteItemById(contextItemId);
            });
        }

        QMenu* colorMenu = menu.addMenu("Label Color");
        struct LabelColor { const char* name; uint32_t rgba; };
        static const LabelColor kColors[] = {
            {"Default",     0xFF888888},
            {"Violet",      0xFF9966CC},
            {"Cerulean",    0xFF4A90D9},
            {"Forest",      0xFF4A9B4A},
            {"Rose",        0xFFCC6699},
            {"Mango",       0xFFCC9933},
            {"Lavender",    0xFFBB88DD},
            {"Caribbean",   0xFF33CCAA},
            {"Iris",        0xFF6666CC},
            {"Custom...",   0x00000000},
        };
        for (const auto& lc : kColors) {
            QAction* a = colorMenu->addAction(lc.name);
            if (lc.rgba != 0x00000000) {
                QPixmap px(12, 12);
                px.fill(QColor::fromRgba(lc.rgba));
                a->setIcon(QIcon(px));
            }
            uint32_t rgba = lc.rgba;
            connect(a, &QAction::triggered, this,
                    [this, contextItemId, rgba]() {
                uint32_t finalColor = rgba;
                if (rgba == 0x00000000) {
                    QColor picked = QColorDialog::getColor(Qt::white, this, "Label Color");
                    if (!picked.isValid()) return;
                    finalColor = picked.rgba();
                }
                const int itemIndex = m_grid->indexOfItemId(contextItemId);
                if (itemIndex >= 0)
                    m_grid->setItemLabelColor(itemIndex, finalColor);
                syncListView();
            });
        }

        menu.exec(globalPos);
    });

    m_scrollArea->setWidget(m_grid);
    m_scrollArea->setVisible(false); // Start in list view
    mainLayout->addWidget(m_scrollArea, 1);

    // -- Bottom bar (Premiere Pro style) ---------------------------------
    // Left: list view, icon view, zoom slider, sort button
    // Right: new bin, import media, delete
    auto* bottomBar = new QWidget(this);
    bottomBar->setObjectName(QStringLiteral("BinActions"));
    bottomBar->setFixedHeight(26);
    bottomBar->setStyleSheet(QStringLiteral(
        "QWidget { background: %1; border-top: 1px solid %2; }")
        .arg(Theme::hex(Theme::colors().surface1))
        .arg(Theme::hex(Theme::colors().border)));
    auto* bottomLayout = new QHBoxLayout(bottomBar);
    bottomLayout->setContentsMargins(4, 0, 4, 0);
    bottomLayout->setSpacing(2);

    // List view button
    m_btnListView = new QToolButton(bottomBar);
    m_btnListView->setText(QStringLiteral("\u2630")); // ?
    m_btnListView->setToolTip("List View");
    m_btnListView->setFixedSize(22, 22);
    m_btnListView->setCheckable(true);
    m_btnListView->setChecked(true);
    m_btnListView->setStyleSheet(smallBtnStyle);
    connect(m_btnListView, &QToolButton::clicked, this, [this]() { setListView(true); });
    bottomLayout->addWidget(m_btnListView);

    // Icon view button
    m_btnIconView = new QToolButton(bottomBar);
    m_btnIconView->setText(QStringLiteral("\u25A6")); // ?
    m_btnIconView->setToolTip("Icon View");
    m_btnIconView->setFixedSize(22, 22);
    m_btnIconView->setCheckable(true);
    m_btnIconView->setStyleSheet(smallBtnStyle);
    connect(m_btnIconView, &QToolButton::clicked, this, [this]() { setListView(false); });
    bottomLayout->addWidget(m_btnIconView);

    // Zoom slider
    m_zoomSlider = new QSlider(Qt::Horizontal, bottomBar);
    m_zoomSlider->setRange(30, 300);
    m_zoomSlider->setValue(100);
    m_zoomSlider->setFixedWidth(120);
    m_zoomSlider->setFixedHeight(20);
    m_zoomSlider->setToolTip("Zoom");
    m_zoomSlider->setStyleSheet(QStringLiteral(
        "QSlider::groove:horizontal { background: %1; height: 4px; border-radius: 2px; }"
        "QSlider::handle:horizontal { background: %2; width: 12px; height: 12px; margin: -4px 0; border-radius: 6px; }"
        "QSlider::handle:horizontal:hover { background: %3; }")
        .arg(Theme::hex(Theme::colors().surface3))
        .arg(Theme::hex(Theme::colors().textTertiary))
        .arg(Theme::hex(Theme::colors().textSecondary)));
    connect(m_zoomSlider, &QSlider::valueChanged, this, &ProjectBin::onZoomChanged);
    bottomLayout->addWidget(m_zoomSlider);

    // Sort/menu button
    auto* btnSort = new QToolButton(bottomBar);
    btnSort->setText(QStringLiteral("\u2261")); // =
    btnSort->setToolTip("Sort");
    btnSort->setFixedSize(22, 22);
    btnSort->setStyleSheet(smallBtnStyle);
    connect(btnSort, &QToolButton::clicked, this, [this, btnSort]() {
        QMenu menu(this);
        menu.setStyleSheet(QStringLiteral(
            "QMenu { background: %1; color: %2; border: 1px solid %3; }"
            "QMenu::item:selected { background: %4; }")
            .arg(Theme::hex(Theme::colors().surface2))
            .arg(Theme::hex(Theme::colors().textPrimary))
            .arg(Theme::hex(Theme::colors().border))
            .arg(Theme::hex(Theme::colors().accent)));
        menu.addAction("Sort by Name", this, [this]() {
            m_listWidget->sortByColumn(0, Qt::AscendingOrder);
        });
        menu.addAction("Sort by Type", this, [this]() {
            m_listWidget->sortByColumn(1, Qt::AscendingOrder);
        });
        menu.addAction("Sort by Duration", this, [this]() {
            m_listWidget->sortByColumn(2, Qt::AscendingOrder);
        });
        menu.addSeparator();
        menu.addAction("Auto-Sort into Bins", this, [this]() {
            ensureDefaultBins();
        });
        menu.exec(btnSort->mapToGlobal(QPoint(0, -menu.sizeHint().height())));
    });
    bottomLayout->addWidget(btnSort);

    // Status label (item count)
    m_statusLabel = new QLabel("0 items", this);
    m_statusLabel->setStyleSheet(QStringLiteral(
        "QLabel { background: transparent; color: %1; font-size: %2px; padding: 0 4px; border: none; }")
        .arg(Theme::hex(Theme::colors().textTertiary))
        .arg(Theme::typography().sizeXxs));
    bottomLayout->addWidget(m_statusLabel);

    bottomLayout->addStretch();

    // Right side buttons

    // New Bin button
    auto* newBinBtn = new QToolButton(bottomBar);
    newBinBtn->setText(QStringLiteral("\U0001F4C1")); // ??
    newBinBtn->setToolTip("New Bin (Ctrl+B)");
    newBinBtn->setFixedSize(22, 22);
    newBinBtn->setStyleSheet(smallBtnStyle);
    connect(newBinBtn, &QToolButton::clicked, this, &ProjectBin::createNewBin);
    bottomLayout->addWidget(newBinBtn);

    // Import button
    m_importBtn = new QToolButton(bottomBar);
    m_importBtn->setText(QStringLiteral("+"));
    m_importBtn->setToolTip("Import Media");
    m_importBtn->setFixedSize(22, 22);
    m_importBtn->setStyleSheet(QStringLiteral(
        "QToolButton { background: transparent; border: none; color: %1; "
        "font-size: %4px; font-weight: bold; border-radius: 3px; }"
        "QToolButton:hover { background: %2; color: %3; }")
        .arg(Theme::hex(Theme::colors().textTertiary))
        .arg(Theme::hex(Theme::colors().controlBgHover))
        .arg(Theme::hex(Theme::colors().textPrimary))
        .arg(Theme::typography().sizeBody));
    connect(m_importBtn, &QToolButton::clicked, this, &ProjectBin::importFiles);
    bottomLayout->addWidget(m_importBtn);

    // Create Sequence button (Premiere Pro style — accepts drag-and-drop)
    m_btnCreateSequence = new QToolButton(bottomBar);
    m_btnCreateSequence->setObjectName("CreateSequenceBtn");
    m_btnCreateSequence->setToolTip("Create Sequence (drag media here)");
    m_btnCreateSequence->setFixedSize(22, 22);
    m_btnCreateSequence->setAcceptDrops(true);
    m_btnCreateSequence->setIconSize(QSize(18, 18));
    // Generate a film-reel frame icon matching the sequence icon in the bin
    {
        QColor seqCol = kLabelSequence; // 64, 186, 96 — green tint
        int isz = 18;
        qreal dpr = 2.0;
        QPixmap px(isz * dpr, isz * dpr);
        px.setDevicePixelRatio(dpr);
        px.fill(Qt::transparent);
        QPainter ip(&px);
        ip.setRenderHint(QPainter::Antialiasing);
        ip.setPen(Qt::NoPen);
        // Film frame body
        ip.setBrush(seqCol);
        ip.drawRoundedRect(QRectF(2, 1, isz - 4, isz - 2), 1.5, 1.5);
        // Inner frame
        QColor inner = seqCol.darker(130);
        inner.setAlpha(200);
        ip.setBrush(inner);
        ip.drawRoundedRect(QRectF(4, 3, isz - 8, isz - 6), 1, 1);
        // Sprocket holes
        ip.setBrush(seqCol.lighter(150));
        double holeH = std::max(1.5, (isz - 6) / 5.0);
        for (int i = 0; i < 4; ++i) {
            double y = 2 + (i + 0.5) * ((isz - 4) / 4.0);
            ip.drawRoundedRect(QRectF(0.5, y - holeH / 2, 2, holeH), 0.5, 0.5);
            ip.drawRoundedRect(QRectF(isz - 2.5, y - holeH / 2, 2, holeH), 0.5, 0.5);
        }
        // Play triangle
        ip.setBrush(seqCol.lighter(180));
        QPainterPath tri;
        double cx = isz / 2.0 + 1;
        double cy = isz / 2.0;
        tri.moveTo(cx - 2.5, cy - 2);
        tri.lineTo(cx + 2, cy);
        tri.lineTo(cx - 2.5, cy + 2);
        tri.closeSubpath();
        ip.drawPath(tri);
        ip.end();
        m_btnCreateSequence->setIcon(QIcon(px));
    }
    m_btnCreateSequence->setStyleSheet(QStringLiteral(
        "QToolButton { background: transparent; border: none; color: %1; "
        "font-size: 13px; border-radius: 3px; }"
        "QToolButton:hover { background: %2; color: %3; }"
        "QToolButton:pressed { background: %4; color: %5; }")
        .arg(Theme::hex(Theme::colors().textTertiary))
        .arg(Theme::hex(Theme::colors().controlBgHover))
        .arg(Theme::hex(Theme::colors().textPrimary))
        .arg(Theme::hex(Theme::colors().accentDim))
        .arg(Theme::hex(Theme::colors().accent)));
    connect(m_btnCreateSequence, &QToolButton::clicked, this, &ProjectBin::createNewSequence);
    // Drag-drop on the button is handled by the button's own event filter
    m_btnCreateSequence->installEventFilter(this);
    bottomLayout->addWidget(m_btnCreateSequence);

    // Delete button
    auto* btnDelete = new QToolButton(bottomBar);
    btnDelete->setText(QStringLiteral("\U0001F5D1")); // ??
    btnDelete->setToolTip("Delete Selected");
    btnDelete->setFixedSize(22, 22);
    btnDelete->setStyleSheet(smallBtnStyle);
    connect(btnDelete, &QToolButton::clicked, this, [this]() {
        if (!m_listView && m_grid) {
            const auto* selected = m_grid->selectedItem();
            if (selected && !selected->isFolder && selected->itemId) {
                requestDeleteItemById(selected->itemId);
                return;
            }
        }
        // Simulate Delete key on current selection
        QKeyEvent ev(QEvent::KeyPress, Qt::Key_Delete, Qt::NoModifier);
        eventFilter(m_listWidget, &ev);
    });
    bottomLayout->addWidget(btnDelete);

    mainLayout->addWidget(bottomBar);

    // Only change presentation. Reuse the buttons, their drop targets,
    // tooltips, checked state and existing click handlers.
    auto styleAction = [this](QToolButton* button, BinGlyph glyph) {
        connect(this, &ProjectBin::workspaceAppearanceChanged, button,
                [button, glyph, original = button->icon(), size = button->iconSize()](bool active) {
            button->setIcon(active ? binIcon(glyph) : original);
            button->setIconSize(active ? QSize(16, 16) : size);
            WorkspaceTheme::toggleRules(button, active, QStringLiteral(
                "QToolButton { background: transparent; border: none; padding: 1px; }"
                "QToolButton:hover { background: #303030; }"
                "QToolButton:checked, QToolButton:pressed { background: #464646; }"));
        });
    };
    styleAction(m_btnListView, BinGlyph::List);
    styleAction(m_btnIconView, BinGlyph::Grid);
    styleAction(btnSort, BinGlyph::Sort);
    styleAction(newBinBtn, BinGlyph::Folder);
    styleAction(m_importBtn, BinGlyph::Plus);
    styleAction(m_btnCreateSequence, BinGlyph::Sequence);
    styleAction(btnDelete, BinGlyph::Delete);
}

} // namespace rt
