/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include "pane_dividers.h"

#include "render.h"

#include <std/tst/ut.h>

using namespace stl;

STD_TEST_SUITE(PaneDividers) {
    // Two panes side by side, each with cells in hand.
    STD_TEST(PackedPaneColumnsCarryBothEdges) {
        PaneFrame frame;
        frame.cellX = 10;
        frame.columns = 9;
        const u32 packed = packPaneColumns(frame);
        STD_INSIST((packed & 0xffffu) == 10);
        STD_INSIST((packed >> 16) == 19);
    }

    // A pane at the window origin still reports a nonzero right edge:
    // packing the left edge alone would make every selection empty.
    STD_TEST(PackedPaneColumnsAtTheOrigin) {
        PaneFrame frame;
        frame.cellX = 0;
        frame.columns = 4;
        const u32 packed = packPaneColumns(frame);
        STD_INSIST((packed & 0xffffu) == 0);
        STD_INSIST((packed >> 16) == 4);
    }

    // The bug this mirrors: a linear selection covers whole rows between
    // its endpoints, and in the GPU shader the row test had no x bound -
    // it painted those rows across the divider into the sibling pane.
    // The pane bound must cut the run at the pane's own edges.
    STD_TEST(LinearSelectionStopsAtThePaneEdges) {
        // The pane holds window columns 10..18. A drag from pane cell 2 to
        // pane cell 8 becomes window (12,0) -> (18,2) once the backend
        // shifts it, so the run's middle row spans 12..18.
        const u32 paneColumns = 10 | (19u << 16);
        const auto covers = [&](int column, int row) {
            return selectionCovers(paneColumns, false, 12, 0, 18, 2, column, row);
        };
        // The first row of a multi-row run spans from the anchor to the
        // pane's last column...
        STD_INSIST(covers(12, 0));
        STD_INSIST(covers(17, 0));
        STD_INSIST(covers(18, 0));
        STD_INSIST(!covers(19, 0));
        // ...the last row stops at its endpoint...
        STD_INSIST(covers(12, 2));
        STD_INSIST(covers(17, 2));
        STD_INSIST(!covers(18, 2));
        // ...and the middle row covers the pane's whole width, never
        // carrying on across the divider into the sibling pane.
        STD_INSIST(covers(12, 1));
        STD_INSIST(covers(17, 1));
        STD_INSIST(covers(18, 1));
        STD_INSIST(!covers(19, 1));
        STD_INSIST(!covers(30, 1));
        // Nor does the run reach back past the pane's first column.
        STD_INSIST(!covers(9, 1));
        // Rows outside the selection are untouched.
        STD_INSIST(!covers(12, 3));
    }

    // Rectangular selections were already bounded by their own rect, and
    // still must not spill outside the pane.
    STD_TEST(RectangularSelectionStopsAtThePaneEdges) {
        const u32 paneColumns = 10 | (19u << 16);
        STD_INSIST(selectionCovers(paneColumns, true, 12, 0, 14, 1, 12, 0));
        STD_INSIST(selectionCovers(paneColumns, true, 12, 0, 14, 1, 13, 1));
        STD_INSIST(!selectionCovers(paneColumns, true, 12, 0, 14, 1, 14, 0));
        STD_INSIST(!selectionCovers(paneColumns, true, 12, 0, 14, 1, 12, 2));
        STD_INSIST(!selectionCovers(paneColumns, true, 12, 0, 20, 1, 19, 0));
    }

    // A selection made whole-pane: every row from the top endpoint to the
    // bottom one, bounded to the pane on both sides.
    STD_TEST(WholePaneSelectionStaysInsideThePane) {
        // A pane at the window origin, selected across its whole width.
        const u32 paneColumns = 9u << 16;
        STD_INSIST(selectionCovers(paneColumns, false, 0, 0, 9, 2, 8, 1));
        STD_INSIST(!selectionCovers(paneColumns, false, 0, 0, 9, 2, 9, 1));
    }
}
