/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#pragma once

#include <std/sys/types.h>

#include <stddef.h>

struct PaneFrame;

// Divider geometry shared by every renderer: which grid cells are the
// one-cell separators between panes, and which strokes to draw there.
// The reference, Metal and Vulkan backends must agree cell for cell, so
// this lives in one place rather than once per backend.

// Whether the pane's rectangle covers the cell.
bool paneCovers(const PaneFrame& frame, int column, int row);

// Whether any pane of the frame covers the cell.
bool paneCoversAny(const PaneFrame* frames, size_t count, int column, int row);

// Separator columns and rows come from pane edges, not from neighbouring
// cells: at a junction every orthogonal neighbour is itself a separator
// cell, so a neighbour test would paint the crossing as plain padding and
// leave a one-cell gap in both lines. A column is a vertical separator
// when panes with overlapping rows end and start across it; a row is a
// horizontal separator by the same argument on the other axis.
bool paneSeparatorColumn(const PaneFrame* frames, size_t count, int column);
bool paneSeparatorRow(const PaneFrame* frames, size_t count, int row);

// Whether the focused pane touches the cell. Straight runs touch it
// orthogonally, a junction cell only diagonally (its orthogonal
// neighbours are separator cells themselves), so all eight neighbours
// count. Callers only ask about cells no pane covers.
bool paneBesideFocused(const PaneFrame& focused, int column, int row);

// The pane's column range packed into the one push-constant word the
// compute shader gets: left in the low half, right (exclusive) in the
// high half. A linear selection run covers whole rows, so the shader
// needs the pane's own bounds or the run spills across the divider into
// the neighbouring pane.
u32 packPaneColumns(const PaneFrame& frame);

// Whether a selection covers the cell. This is the CPU mirror of
// selectedCoordinate() in render.comp - the two must stay in lockstep.
// Every coordinate is a window cell: the backends shift the pane-local
// selection rect by the pane origin before presenting it, and
// paneColumns (see packPaneColumns) bounds the run to this pane, which is
// what keeps a linear selection from painting into a sibling.
bool selectionCovers(u32 paneColumns, bool rectangular, int selectionLeft, int selectionTop, int selectionRight, int selectionBottom, int column, int row);
