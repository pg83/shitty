/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#pragma once

#include <std/str/view.h>
#include <std/sys/types.h>

#include <signal.h>
#include <stddef.h>

struct Composer;
struct Vterm;

// One pane of the active tab as the renderer needs it: its terminal, its
// grid in cells, where that grid sits in window cells, and whether it
// holds input focus. Panes of a tab tile the window grid with one-cell
// separators between them.
struct VisiblePane {
    Vterm* terminal = nullptr;
    // The pane's session id: monotonic per spawn and never reused, so a
    // renderer can tell its retained cells at a slot apart from the
    // cells of the different pane that now occupies the slot.
    u64 id = 0;
    u16 columns = 0;
    u16 rows = 0;
    u16 cellX = 0;
    u16 cellY = 0;
    bool focused = false;
};

enum class PaneDirection : u8 {
    Left,
    Right,
    Up,
    Down,
};

// The terminals behind one window, and which of them the window shows.
struct SessionSet {
    // The focused pane's terminal of the active tab - the one terminal
    // keyboard input and window chrome belong to. Session creation,
    // selection and death are driven by the tab and pane actions
    // registered at create().
    virtual Vterm* activeTerminal() const = 0;
    // The panes of the active tab, in layout order: exactly what a frame
    // presents. The focused pane is the activeTerminal().
    virtual size_t visiblePaneCount() const = 0;
    virtual bool visiblePane(size_t index, VisiblePane& out) const = 0;
    bool focusedVisiblePane(VisiblePane& pane) const {
        const size_t count = visiblePaneCount();
        for (size_t i = 0; i < count; ++i) {
            if (visiblePane(i, pane) && pane.focused) {
                return true;
            }
        }
        return false;
    }
    // The tab model a window chrome projects: the live sessions in
    // visual order. Every model mutation and every title change commits
    // its state first and then notifies
    // composer.sessionsChangedListeners.
    virtual size_t count() const = 0;
    // Stable across pane changes and tab compaction. Zero means no tab.
    virtual u64 tabId(size_t index) const = 0;
    size_t indexForTab(u64 id) const {
        for (size_t index = 0; index < count(); ++index) {
            if (tabId(index) == id) {
                return index;
            }
        }
        return count();
    }
    virtual size_t activeIndex() const = 0;
    // The session's last published title; empty until its shell set one.
    virtual stl::StringView title(size_t index) const = 0;
    virtual stl::StringView manualTitle(size_t) const { return {}; }
    virtual void activate(size_t index) = 0;
    // Set (or, with an empty title, clear) the tab's manual name. A
    // manual name wins over the focused pane's published title until
    // cleared.
    virtual bool renameTab(size_t index, stl::StringView title) = 0;
    virtual void newSession() = 0;
    // False when the closed session was the last one: the caller owns
    // the decision to close the window.
    virtual bool close(size_t index) = 0;
    // Prepare a pane context menu for a right-click at window pixels:
    // focus the pane under the point (or keep the focused pane for a
    // press on a separator) and report whether that pane offers a
    // menu - its application has not taken the mouse. visibleIndex
    // receives the pane's visible index (see visiblePane()).
    //
    // Focus moves only for a menu that will actually be offered: a pane
    // that took the mouse, or one collapsed out of the visible set, keeps
    // the tab's focus where it was. Callers that treat a modifier as
    // "not a menu" (Shift for the selection gesture) must still let the
    // press focus the pane under the point, which pointerButton() does
    // before this is called.
    virtual bool prepareContextMenu(int pixelX, int pixelY, int& visibleIndex) = 0;
    // Split the focused pane of the active tab, tmux-style. A vertical
    // split divides side by side, a horizontal one stacks. The new pane
    // runs the same launch command and takes focus. False when the pane
    // is too small to divide.
    virtual bool splitVertical() = 0;
    virtual bool splitHorizontal() = 0;
    // Close the focused pane; with one pane left it closes the tab and
    // reports like close() on it.
    virtual bool closeFocusedPane() = 0;
    // Pane focus walks: cyclically through the layout order, or to the
    // neighbour sharing the edge in the given direction.
    virtual bool focusNextPane() = 0;
    virtual bool focusPreviousPane() = 0;
    virtual bool focusPane(PaneDirection direction) = 0;
    // The number of live sessions, readable from a signal handler.
    static volatile sig_atomic_t liveSessions;

    static SessionSet* create(Composer& composer);
};
