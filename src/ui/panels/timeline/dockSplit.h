#pragma once
#include <QtWidgets>
namespace review
{
// Clear the native floating state before tabifying across two main windows.
// Raising an already raised native window does not select its new Qt tab.
inline void joinTabs(QMainWindow *host,QDockWidget *target,QDockWidget *panel)
{
    if(auto source=qobject_cast<QMainWindow*>(panel->parentWidget()))
        source->removeDockWidget(panel);
    panel->setFloating(false);
    host->tabifyDockWidget(target,panel);
    panel->show();
    panel->raise();
    if(host->layout()) host->layout()->activate();
    // The tab bar may be created only after the first layout pass.
    panel->raise();
}

// QMainWindow splits after a single dock. Preserve the target stack by peeling off
// its sibling tabs, splitting the remaining slot, then reattaching the siblings.
inline void splitPanel(QMainWindow *host, QDockWidget *target, QDockWidget *panel, Qt::Orientation axis, bool before)
{
    const bool updates = host->updatesEnabled();
    host->setUpdatesEnabled(false);
    auto peers = host->tabifiedDockWidgets(target);
    peers.removeAll(panel);
    if (auto source = qobject_cast<QMainWindow *>(panel->parentWidget()))
        source->removeDockWidget(panel);
    panel->setFloating(false);
    const auto span = axis == Qt::Horizontal ? target->width() : target->height();
    // Reserve a clean sibling beside the original tab group. When a tab group's
    // own axis matches the split Qt inserts another tab, so nest across it.
    QDockWidget slot(host);
    slot.setObjectName("ReviewSplitSlot");
    auto area = host->dockWidgetArea(target);
    auto defaultAxis = (area==Qt::LeftDockWidgetArea || area==Qt::RightDockWidgetArea) ? Qt::Vertical:Qt::Horizontal;
    auto cross = axis==Qt::Vertical ? Qt::Horizontal:Qt::Vertical;
    auto splitAxis = !peers.empty() && axis==defaultAxis ? cross:axis;
    for (auto peer : peers)
        host->removeDockWidget(peer);
    host->splitDockWidget(target, &slot, splitAxis);
    slot.show();
    if (splitAxis!=axis) {
        host->removeDockWidget(target);
        host->splitDockWidget(&slot,before?target:panel,axis);
        host->tabifyDockWidget(&slot,before?panel:target);
    } else if(before) {
        host->tabifyDockWidget(target,panel);
        host->removeDockWidget(target);
        host->tabifyDockWidget(&slot,target);
    } else {
        host->tabifyDockWidget(&slot,panel);
    }
    host->removeDockWidget(&slot);
    target->show();
    panel->show();
    for (auto peer : peers)
    {
        host->tabifyDockWidget(target, peer);
        peer->show();
    }
    target->raise();
    host->resizeDocks({target, panel}, {std::max(1, span * 2 / 3), std::max(1, span / 3)}, axis);
    host->setUpdatesEnabled(updates);
}
} // namespace review
