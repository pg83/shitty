/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#pragma once

#include <std/sys/types.h>
#include <std/lib/vector.h>

// One pane's rectangle in window cells. Separator cells between panes
// belong to no rectangle.
struct PaneRect {
    u64 paneId = 0;
    u16 x = 0;
    u16 y = 0;
    u16 columns = 0;
    u16 rows = 0;
};

// The binary split tree behind one tab's panes, tmux-shaped: a leaf is a
// pane, an internal node divides its rectangle between two subtrees along
// one axis with a one-cell separator. Nodes are addressed by index, so the
// vector may reallocate freely; removing a leaf copies its sibling subtree
// root over the parent slot and orphans the dead nodes. An internal node
// carries its first subtree's share so a window resize rescales the tree;
// splits currently always set it to an even half.
struct PaneLayout {
    struct Node {
        bool leaf = true;
        u64 paneId = 0;
        // Alongside (vertical separator) when true, stacked otherwise.
        bool vertical = false;
        // The first subtree's fraction of the axis, in per-mille. Splits
        // write 500; nothing else moves it until divider dragging exists.
        u16 sharePermille = 500;
        int first = -1;
        int second = -1;
    };

    // The smallest pane a split will create, in cells. The separator
    // between the halves is extra.
    static constexpr u16 minimumCells = 2;

    void init(u64 paneId);
    // Divide the named leaf in two. axisCells is the leaf's current size
    // along the split axis; a leaf too small for two minimum panes plus
    // the separator refuses. A pane that is not in the live tree refuses
    // too: remove() leaves its slots behind, and splitting one of those
    // would report success while changing nothing reachable.
    bool split(u64 paneId, bool vertical, u64 newPaneId, u16 axisCells);
    void remove(u64 paneId);
    bool empty() const;
    void layout(u16 width, u16 height, stl::Vector<PaneRect>& out) const;

    stl::Vector<Node> nodes;
    int root = -1;

private:
    // Live tree only: a node counts when it is reachable from root, so
    // orphaned slots from earlier removals can never match.
    int findLeaf(u64 paneId) const;
    int findLeafUnder(int node, u64 paneId) const;
    int findParent(int node, int leaf) const;
    int copySubtree(int src, stl::Vector<Node>& dst) const;
    void rebuild();
    void assign(int node, u16 x, u16 y, u16 width, u16 height, stl::Vector<PaneRect>& out) const;
};
