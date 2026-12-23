/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include "pane_layout.h"

#include <std/alg/minmax.h>

using namespace stl;

void PaneLayout::init(u64 paneId) {
    nodes.clear();
    nodes.pushBack({true, paneId, false, 500, -1, -1});
    root = 0;
}

int PaneLayout::findLeafUnder(int nodeIndex, u64 paneId) const {
    if (nodeIndex < 0) {
        return -1;
    }
    const Node& node = nodes[(size_t)(nodeIndex)];
    if (node.leaf) {
        return node.paneId == paneId ? nodeIndex : -1;
    }
    const int found = findLeafUnder(node.first, paneId);
    return found >= 0 ? found : findLeafUnder(node.second, paneId);
}

int PaneLayout::findLeaf(u64 paneId) const {
    // Reachable slots only: remove() orphans the dead leaf in place, and a
    // stale slot still carries its old pane id.
    return findLeafUnder(root, paneId);
}

bool PaneLayout::split(u64 paneId, bool vertical, u64 newPaneId, u16 axisCells) {
    if (axisCells < 2 * minimumCells + 1) {
        return false;
    }
    const int leaf = findLeaf(paneId);
    if (leaf < 0) {
        return false;
    }
    const int first = (int)(nodes.length());
    nodes.pushBack({true, paneId, false, 500, -1, -1});
    nodes.pushBack({true, newPaneId, false, 500, -1, -1});
    Node& node = nodes.mut((size_t)(leaf));
    node.leaf = false;
    node.vertical = vertical;
    node.sharePermille = 500;
    node.first = first;
    node.second = first + 1;
    return true;
}

int PaneLayout::findParent(int nodeIndex, int leafIndex) const {
    const Node& node = nodes[(size_t)(nodeIndex)];
    if (node.leaf) {
        return -1;
    }
    if (node.first == leafIndex || node.second == leafIndex) {
        return nodeIndex;
    }
    const int above = findParent(node.first, leafIndex);
    return above >= 0 ? above : findParent(node.second, leafIndex);
}

void PaneLayout::remove(u64 paneId) {
    const int leaf = findLeaf(paneId);
    if (leaf < 0) {
        return;
    }
    if (leaf == root) {
        root = -1;
        return;
    }
    // Only the live tree counts: orphaned slots from earlier removals
    // still reference the same children, and collapsing through one
    // would leave the live tree pointing at the dead leaf.
    const int parent = findParent(root, leaf);
    if (parent < 0) {
        return;
    }
    const Node& node = nodes[(size_t)(parent)];
    const int sibling = node.first == leaf ? node.second : node.first;
    nodes.mut((size_t)(parent)) = nodes[(size_t)(sibling)];
    // Removals orphan their slots in place; a long-lived tab doing
    // split/close cycles would otherwise grow the vector without bound.
    if (nodes.length() > 128) {
        rebuild();
    }
}

int PaneLayout::copySubtree(int src, Vector<Node>& dst) const {
    if (src < 0) {
        return -1;
    }
    // Copy first: growing dst may reallocate it, and the recursion
    // reads no member state back through a held reference.
    const Node copy = nodes[(size_t)(src)];
    const int at = (int)(dst.length());
    dst.pushBack(copy);
    if (!copy.leaf) {
        const int first = copySubtree(copy.first, dst);
        const int second = copySubtree(copy.second, dst);
        dst.mut((size_t)(at)).first = first;
        dst.mut((size_t)(at)).second = second;
    }
    return at;
}

void PaneLayout::rebuild() {
    Vector<Node> live;
    const int newRoot = copySubtree(root, live);
    nodes.xchg(live);
    root = newRoot;
}

bool PaneLayout::empty() const {
    return root < 0;
}

void PaneLayout::assign(int nodeIndex, u16 x, u16 y, u16 width, u16 height, Vector<PaneRect>& out) const {
    const Node& node = nodes[(size_t)(nodeIndex)];
    if (node.leaf) {
        out.pushBack({node.paneId, x, y, width, height});
        return;
    }
    const u32 axis = node.vertical ? width : height;
    // Keep the last cell for a terminal when no divider can fit.
    const u32 divider = axis > 1 ? 1 : 0;
    const u32 usable = axis - divider;
    u32 firstSize = usable * node.sharePermille / 1000;
    if (usable >= 2 * minimumCells) {
        firstSize = max<u32>(minimumCells, min<u32>(firstSize, usable - minimumCells));
    } else {
        firstSize = usable / 2;
    }
    const u32 secondSize = usable - firstSize;
    if (node.vertical) {
        assign(node.first, x, y, (u16)(firstSize), height, out);
        assign(node.second, (u16)(x + firstSize + divider), y, (u16)(secondSize), height, out);
    } else {
        assign(node.first, x, y, width, (u16)(firstSize), out);
        assign(node.second, x, (u16)(y + firstSize + divider), width, (u16)(secondSize), out);
    }
}

void PaneLayout::layout(u16 width, u16 height, Vector<PaneRect>& out) const {
    out.clear();
    if (root >= 0) {
        assign(root, 0, 0, width, height, out);
    }
}
