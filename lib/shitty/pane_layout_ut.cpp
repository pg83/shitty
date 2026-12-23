/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include "pane_layout.h"

#include <std/tst/ut.h>
#include <std/lib/vector.h>

using namespace stl;

namespace {
    static const PaneRect* findRect(const Vector<PaneRect>& rects, u64 paneId) {
        for (size_t at = 0; at < rects.length(); ++at) {
            if (rects[at].paneId == paneId) {
                return &rects[at];
            }
        }
        return nullptr;
    }
}

STD_TEST_SUITE(PaneLayout) {
    STD_TEST(SinglePaneFillsTheWindow) {
        PaneLayout layout;
        layout.init(1);
        Vector<PaneRect> rects;
        layout.layout(80, 24, rects);

        STD_INSIST(rects.length() == 1);
        STD_INSIST(rects[0].paneId == 1);
        STD_INSIST(rects[0].x == 0 && rects[0].y == 0);
        STD_INSIST(rects[0].columns == 80 && rects[0].rows == 24);
    }

    STD_TEST(VerticalSplitLeavesASeparatorColumn) {
        PaneLayout layout;
        layout.init(1);
        STD_INSIST(layout.split(1, true, 2, 80));
        Vector<PaneRect> rects;
        layout.layout(80, 24, rects);

        STD_INSIST(rects.length() == 2);
        const PaneRect* const first = findRect(rects, 1);
        const PaneRect* const second = findRect(rects, 2);
        STD_INSIST(first != nullptr && second != nullptr);
        // 79 usable cells split 39/40 around the separator column.
        STD_INSIST(first->columns == 39 && first->x == 0);
        STD_INSIST(second->columns == 40 && second->x == 40);
        STD_INSIST(first->rows == 24 && second->rows == 24);
    }

    STD_TEST(HorizontalSplitStacks) {
        PaneLayout layout;
        layout.init(1);
        STD_INSIST(layout.split(1, false, 2, 24));
        Vector<PaneRect> rects;
        layout.layout(80, 24, rects);

        const PaneRect* const first = findRect(rects, 1);
        const PaneRect* const second = findRect(rects, 2);
        STD_INSIST(first != nullptr && second != nullptr);
        STD_INSIST(first->rows == 11 && first->y == 0);
        STD_INSIST(second->rows == 12 && second->y == 12);
        STD_INSIST(first->columns == 80 && second->columns == 80);
    }

    STD_TEST(NestedSplitAndRemoveRestoresTheSibling) {
        PaneLayout layout;
        layout.init(1);
        STD_INSIST(layout.split(1, true, 2, 80));
        STD_INSIST(layout.split(2, false, 3, 24));
        Vector<PaneRect> rects;
        layout.layout(80, 24, rects);
        STD_INSIST(rects.length() == 3);
        const PaneRect* const right = findRect(rects, 2);
        STD_INSIST(right != nullptr && right->rows == 11);

        layout.remove(3);
        layout.layout(80, 24, rects);
        STD_INSIST(rects.length() == 2);
        const PaneRect* const restored = findRect(rects, 2);
        STD_INSIST(restored != nullptr);
        STD_INSIST(restored->rows == 24 && restored->columns == 40);
        STD_INSIST(findRect(rects, 3) == nullptr);
    }

    STD_TEST(RemoveLastPaneEmptiesTheTree) {
        PaneLayout layout;
        layout.init(1);
        layout.remove(1);
        STD_INSIST(layout.empty());
        Vector<PaneRect> rects;
        layout.layout(80, 24, rects);
        STD_INSIST(rects.length() == 0);
    }

    STD_TEST(SplitRefusesAPaneTooSmallToDivide) {
        PaneLayout layout;
        layout.init(1);
        // Two minimum panes plus the separator need 5 cells.
        STD_INSIST(!layout.split(1, true, 2, 4));
        STD_INSIST(layout.split(1, true, 2, 5));
        Vector<PaneRect> rects;
        layout.layout(5, 24, rects);
        STD_INSIST(rects.length() == 2);
        STD_INSIST(rects[0].columns == 2 && rects[1].columns == 2);
    }

    STD_TEST(SplitCloseCyclesDoNotGrowTheTreeForever) {
        PaneLayout layout;
        layout.init(1);
        for (u64 cycle = 0; cycle < 200; ++cycle) {
            const u64 fresh = 1000 + cycle;
            STD_INSIST(layout.split(1, cycle % 2 != 0, fresh, 80));
            layout.remove(fresh);
        }
        // Removals orphan slots in place; the tree compacts instead of
        // accumulating them without bound.
        STD_INSIST(layout.nodes.length() <= 160);
        Vector<PaneRect> rects;
        layout.layout(80, 24, rects);
        STD_INSIST(rects.length() == 1);
        STD_INSIST(rects[0].paneId == 1 && rects[0].columns == 80 && rects[0].rows == 24);
    }

    STD_TEST(RemovedPaneIsNotSplittableOrRemovableFromItsOrphanedSlot) {
        PaneLayout layout;
        layout.init(1);
        STD_INSIST(layout.split(1, true, 2, 80));
        // Closing the first pane leaves pane 2 as the whole tree; its
        // old sibling slot still carries pane 1's id.
        layout.remove(1);
        Vector<PaneRect> rects;
        layout.layout(80, 24, rects);
        STD_INSIST(rects.length() == 1 && rects[0].paneId == 2);
        // The orphaned slot must not answer for pane 1: a split through
        // it would report success and leave the new pane unreachable,
        // and a remove through it would silently do nothing.
        STD_INSIST(!layout.split(1, true, 3, 80));
        layout.remove(1);
        layout.layout(80, 24, rects);
        STD_INSIST(rects.length() == 1 && rects[0].paneId == 2);
        // The live pane still splits normally.
        STD_INSIST(layout.split(2, false, 4, 24));
        layout.layout(80, 24, rects);
        STD_INSIST(rects.length() == 2);
        STD_INSIST(findRect(rects, 4) != nullptr);
    }

    STD_TEST(SplitAfterSiblingRemovalFindsTheLiveLeaf) {
        PaneLayout layout;
        layout.init(1);
        STD_INSIST(layout.split(1, true, 2, 80));
        // Removing the new pane collapses the split onto pane 1 at the
        // full width, orphaning both leaves of the old split in place.
        layout.remove(2);
        // Splitting the survivor again must grow the live tree, not one
        // of those orphaned slots: the fresh pane has to be reachable.
        STD_INSIST(layout.split(1, false, 3, 24));
        Vector<PaneRect> rects;
        layout.layout(80, 24, rects);
        STD_INSIST(rects.length() == 2);
        const PaneRect* const survivor = findRect(rects, 1);
        const PaneRect* const fresh = findRect(rects, 3);
        STD_INSIST(survivor != nullptr && fresh != nullptr);
        STD_INSIST(survivor->columns == 80 && survivor->rows == 11);
        STD_INSIST(fresh->columns == 80 && fresh->rows == 12);
        // Closing the survivor now leaves the fresh pane alone, and the
        // orphaned slot that still carries its id must not stand in.
        layout.remove(1);
        layout.layout(80, 24, rects);
        STD_INSIST(rects.length() == 1);
        STD_INSIST(rects[0].paneId == 3 && rects[0].columns == 80 && rects[0].rows == 24);
    }

    STD_TEST(WindowResizeRescalesShares) {
        PaneLayout layout;
        layout.init(1);
        STD_INSIST(layout.split(1, true, 2, 80));
        Vector<PaneRect> rects;
        layout.layout(40, 12, rects);

        const PaneRect* const first = findRect(rects, 1);
        const PaneRect* const second = findRect(rects, 2);
        STD_INSIST(first != nullptr && second != nullptr);
        STD_INSIST(first->columns == 19 && second->columns == 20);
        STD_INSIST(first->rows == 12 && second->rows == 12);
    }
}
