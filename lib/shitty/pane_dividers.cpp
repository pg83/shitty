/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include "pane_dividers.h"

#include "render.h"

bool paneCovers(const PaneFrame& frame, int column, int row) {
    return column >= (int)(frame.cellX) && column < (int)(frame.cellX) + (int)(frame.columns) && row >= (int)(frame.cellY) && row < (int)(frame.cellY) + (int)(frame.rows);
}

bool paneCoversAny(const PaneFrame* frames, size_t count, int column, int row) {
    for (size_t index = 0; index < count; ++index) {
        if (paneCovers(frames[index], column, row)) {
            return true;
        }
    }
    return false;
}

bool paneSeparatorColumn(const PaneFrame* frames, size_t count, int column) {
    for (size_t left = 0; left < count; ++left) {
        const PaneFrame& a = frames[left];
        if ((int)(a.cellX) + (int)(a.columns) != column) {
            continue;
        }
        for (size_t right = 0; right < count; ++right) {
            const PaneFrame& b = frames[right];
            if ((int)(b.cellX) != column + 1) {
                continue;
            }
            const int top = (int)(a.cellY) > (int)(b.cellY) ? (int)(a.cellY) : (int)(b.cellY);
            const int bottomA = (int)(a.cellY) + (int)(a.rows);
            const int bottomB = (int)(b.cellY) + (int)(b.rows);
            if (top < (bottomA < bottomB ? bottomA : bottomB)) {
                return true;
            }
        }
    }
    return false;
}

bool paneSeparatorRow(const PaneFrame* frames, size_t count, int row) {
    for (size_t above = 0; above < count; ++above) {
        const PaneFrame& a = frames[above];
        if ((int)(a.cellY) + (int)(a.rows) != row) {
            continue;
        }
        for (size_t below = 0; below < count; ++below) {
            const PaneFrame& b = frames[below];
            if ((int)(b.cellY) != row + 1) {
                continue;
            }
            const int left = (int)(a.cellX) > (int)(b.cellX) ? (int)(a.cellX) : (int)(b.cellX);
            const int rightA = (int)(a.cellX) + (int)(a.columns);
            const int rightB = (int)(b.cellX) + (int)(b.columns);
            if (left < (rightA < rightB ? rightA : rightB)) {
                return true;
            }
        }
    }
    return false;
}

u32 packPaneColumns(const PaneFrame& frame) {
    const u32 left = frame.cellX;
    const u32 right = (u32)(frame.cellX) + (u32)(frame.columns);
    return left | (right << 16);
}

bool selectionCovers(u32 paneColumns, bool rectangular, int selectionLeft, int selectionTop, int selectionRight, int selectionBottom, int column, int row) {
    if (column < (int)(paneColumns & 0xffffu) || column >= (int)(paneColumns >> 16)) {
        return false;
    }
    if (rectangular) {
        return row >= selectionTop && row <= selectionBottom && column >= selectionLeft && column < selectionRight;
    }
    return (row > selectionTop && row < selectionBottom) || (row == selectionTop && column >= selectionLeft && (row < selectionBottom || column < selectionRight)) || (row == selectionBottom && column < selectionRight && (row > selectionTop || column > selectionLeft));
}

bool paneBesideFocused(const PaneFrame& focused, int column, int row) {
    for (int rowOffset = -1; rowOffset <= 1; ++rowOffset) {
        for (int columnOffset = -1; columnOffset <= 1; ++columnOffset) {
            if (paneCovers(focused, column + columnOffset, row + rowOffset)) {
                return true;
            }
        }
    }
    return false;
}
