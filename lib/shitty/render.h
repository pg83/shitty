/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#pragma once

#include <std/sys/types.h>

#include <stddef.h>

namespace stl {
    class Buffer;
    class ObjPool;
}

struct Composer;
struct TerminalCell;
struct TerminalUpdate;
struct Vterm;

namespace plt {
    struct RenderContext;
}

// One visible pane of one frame. update is null when the pane has no new
// damage: its retained cells redraw as they stand. columns/rows and the
// cell origin describe the pane's rectangle inside the window grid.
struct PaneFrame {
    const TerminalUpdate* update = nullptr;
    // The terminal behind this pane, and its session id (see
    // VisiblePane::id). Renderers key their retained cells by frame
    // slot, so the id tells them when a different terminal now owns the
    // slot: its retained cells describe the previous occupant and must
    // never be presented as this pane's. The terminal pointer lets a
    // backend ask for a full expose when its shaping invalidated this
    // pane's retained strips (see the arena generation handling).
    Vterm* terminal = nullptr;
    u64 paneId = 0;
    u16 columns = 0;
    u16 rows = 0;
    u16 cellX = 0;
    u16 cellY = 0;
    bool focused = false;
};

struct Renderer {
    // The single-pane convenience: presents one full-window update. Real
    // frames go through updatePanes(), which every backend must provide.
    // This wrapper needs the window's own geometry to build that frame, so
    // a backend cannot get it from the base class - it is pure here to
    // keep a partially implemented backend a compile error rather than a
    // renderer that silently presents nothing.
    virtual bool update(const TerminalUpdate& update) = 0;
    virtual bool updatePanes(const PaneFrame* frames, size_t count) = 0;
    virtual bool repaint() = 0;
    // The last presented frame as tightly packed RGB rows, for parity
    // tests against the reference renderer; false when the backend
    // cannot read its output back.
    virtual bool captureOutput(stl::Buffer& rgb, u32& width, u32& height);

    // The renderer and everything it registers live in `pool`; destroying
    // the pool (composer.rendererPool for the interactive renderer) tears
    // the renderer down completely. A renderer that loses its surface
    // drops that pool itself from inside update()/repaint() and leaves
    // composer.renderer null for frame() to rebuild.
    static Renderer* create(Composer& composer, stl::ObjPool& pool, const plt::RenderContext& context);

    static u32 cellAttributes(const TerminalCell& cell);
};
