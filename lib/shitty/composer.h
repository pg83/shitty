/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#pragma once

#include "options.h"
#include "terminal_layout.h"

#include <lib/vterm/vt_config.h>
#include <lib/vterm/vt_geometry.h>
#include <lib/vterm/cell_extra_store.h>

#include <std/lib/list.h>
#include <std/sys/types.h>
#include <std/mem/obj_pool.h>

namespace stl {
    class ObjPool;
    class Output;
    class SmallObjAllocator;
}

namespace plt {
    struct FiberMutex;
    struct Scheduler;
    struct InputSink;
    struct Platform;
    struct Window;
}

struct Fontpack;
struct Application;
struct Brand;
struct Config;
struct CellExtraStore;
struct Font;
struct FontFace;
struct FontMetrics;
struct FontRenderer;
struct GlyphCache;
struct InputBindings;
struct InputRemap;
struct Options;
struct Renderer;
struct SpanShaper;
struct SessionSet;
struct Pty;
struct LaunchCommand;
struct VtHost;
struct Vterm;
struct VtermTraceFactory;
struct FontRequest;

enum class FontKind : u8;

// A right-click in a pane that the session set offers to the chrome
// before the terminal sees it. Coordinates are window framebuffer pixels;
// paneIndex is the clicked pane of the active tab. A listener that
// presents a menu sets handled so the press (and its release) never
// reach the terminal.
struct ContextMenuRequest {
    int pixelX = 0;
    int pixelY = 0;
    int paneIndex = -1;
    bool handled = false;
};

struct WindowUi;

// Application wiring. Components retain Composer itself and read dependencies
// here when needed; they do not cache aliases of these canonical fields.
// Event producers commit state here before notifying listeners.
struct Composer {
    explicit Composer(stl::ObjPool* pool);
    Composer(stl::ObjPool* pool, Brand& brand);

    void setContentScale(float scale);
    void resizeWindow(u32 width, u32 height);
    // Reserve (thicknessPoints > 0) or release (0) the in-window tab
    // strip on one edge. The reservation is in points; resizeWindow
    // converts it to framebuffer pixels at the live content scale, so a
    // display change needs no further say-so from the chrome.
    void updateChromeInsets();
    void setTabStrip(TabPosition position, u16 thicknessPoints, u16 statusPoints);
    // Builds the VtHost adapter over the platform window and installs it
    // with the scheduler; call once the window exists.
    void installVtHost();
    // Installs the platform font backends after command-line options have
    // selected any decorators around them.
    void installFontRenderers();
    // Publishes the semantic config and the UI's scaled border together.
    void setOptions(const Options* options);
    float boxDrawingStroke() const;
    Font* loadFont(stl::ObjPool& owner, const FontRequest& request, FontMetrics& metrics);
    // Adopts a face fresh from a resolver and rasterizes it with the first
    // renderer in fontRenderers that succeeds; null when none does.
    Font* renderFace(stl::ObjPool& owner, FontFace* face, u16 pixels, FontKind kind, FontMetrics& metrics);

    // The embedding pieces of the VT core, handed to Vterm::create
    // explicitly: the grid geometry, the reloadable config slot, the
    // cell-extra slot, and the fiber machinery every terminal shares.
    VtGeometry geometry;
    TerminalLayout layout;
    TabPosition tabStripPosition = TabPosition::Top;
    u16 statusThickness = 0;
    u16 tabStripThickness = 0;
    VtConfigSlot vtConfig;
    VtCellExtras extras;
    stl::SmallObjAllocator* smallObjects = nullptr;
    plt::Scheduler* scheduler = nullptr;
    VtHost* host = nullptr;
    stl::ObjPool* pool = nullptr;
    Brand* brand = nullptr;
    // Owns the renderer and its listeners; dropped and rebuilt wholesale
    // when the renderer loses its surface.
    stl::ObjPool::Ref rendererPool = stl::ObjPool::fromMemory();
    Application* application = nullptr;
    Fontpack* fonts = nullptr;
    // The rasterized-glyph memo shared by every font backend; fonts key
    // it with private namespaces, so it never needs resetting on a font
    // change - stale strikes age out through the byte budget.
    GlyphCache* glyphs = nullptr;
    InputBindings* inputBindings = nullptr;
    // Chord rewriting; created after the options are parsed, so it stays
    // null for early events.
    InputRemap* inputRemap = nullptr;
    // Immutable runtime configuration. The constructor installs zeroed
    // defaults for headless adapters; Config publishes parsed snapshots.
    const Options* opts = nullptr;
    Config* config = nullptr;
    plt::InputSink* input = nullptr;
    Renderer* renderer = nullptr;
    // The render side of the cell grid: shapes rows into strips through
    // fonts. The model never touches it; created with the fontpack
    // machinery and null in purely headless embeddings.
    SpanShaper* shaper = nullptr;
    // Process-lifetime PTY factory and the immutable command each new
    // session launches. Individual handles never leave SessionSet.
    Pty* pty = nullptr;
    const LaunchCommand* launch = nullptr;
    VtermTraceFactory* vtermTraceFactory = nullptr;
    SessionSet* sessions = nullptr;
    plt::Platform* platform = nullptr;
    plt::Window* window = nullptr;

    u16 fontSize = 0;
    WindowUi* windowUi = nullptr;
    float contentScale = 1.0f;
    // The -debug trace file, or -1; debug_trace.cpp writes through it.
    int debugFd = -1;
    // Whether launchd started this process (a Finder, Dock or open(1)
    // launch on macOS). Captured once at startup: launchd adopts any
    // process whose parent exits, so asking again at a config reload
    // would re-classify a shell launch as a desktop one.
    bool desktopLaunch = false;

    // resize commits the core geometry before the host adapter walks
    // this list.
    stl::IntrusiveList resizedListeners;
    // Framebuffer size or text placement changed; no terminal resize implied.
    stl::IntrusiveList layoutChangedListeners;
    stl::IntrusiveList contentScaleChangedListeners;
    stl::IntrusiveList fontChangedListeners;
    // Vterms publish their own undecorated title through the host
    // adapter into this list. The session owner decides whether the
    // source is visible and how the window presents it.
    stl::IntrusiveList titleChangedListeners;
    stl::IntrusiveList configChangedListeners;
    stl::IntrusiveList fontIncListeners;
    stl::IntrusiveList fontDecListeners;
    stl::IntrusiveList fontResetListeners;
    // SessionSet commits its tab model - count, order, active index,
    // labels - and then walks this list; the window chrome projects the
    // model from here.
    stl::IntrusiveList sessionsChangedListeners;
    // Font resolvers are tried in registration order.
    stl::IntrusiveList fontResolvers;
    // Font renderers are tried in registration order; any renderer accepts
    // any resolver's face.
    stl::IntrusiveList fontRenderers;
    // Input producers call input; the router walks this list in registration
    // order and stops at the first handler which accepts the event.
    stl::IntrusiveList inputHandlers;
    // Terminal actions are claimed once for the window. Every terminal
    // pushes its own node here and unlinks it when it stops being the one
    // the window shows, so the action follows the active terminal without
    // the binding table ever being re-registered.
    stl::IntrusiveList copyListeners;
    stl::IntrusiveList pasteListeners;
    stl::IntrusiveList pastePrimaryListeners;
    stl::IntrusiveList pageUpListeners;
    stl::IntrusiveList pageDownListeners;
    void publishAction(stl::IntrusiveList& listeners);
    stl::IntrusiveList newTabListeners;
    stl::IntrusiveList closeTabListeners;
    stl::IntrusiveList prevTabListeners;
    stl::IntrusiveList nextTabListeners;
    // One list per direct-selection chord; index N serves SelectTab1+N.
    stl::IntrusiveList selectTabListeners[9];
    stl::IntrusiveList clearListeners;
    stl::IntrusiveList wordLeftListeners;
    stl::IntrusiveList wordRightListeners;
    stl::IntrusiveList lineStartListeners;
    stl::IntrusiveList lineEndListeners;
    stl::IntrusiveList killLineListeners;
    stl::IntrusiveList eraseWordListeners;
    // Pane actions of the active tab, claimed once for the window like the
    // tab actions above.
    stl::IntrusiveList splitVerticalListeners;
    stl::IntrusiveList splitHorizontalListeners;
    stl::IntrusiveList closePaneListeners;
    stl::IntrusiveList focusPaneLeftListeners;
    stl::IntrusiveList focusPaneRightListeners;
    stl::IntrusiveList focusPaneUpListeners;
    stl::IntrusiveList focusPaneDownListeners;
    stl::IntrusiveList focusPaneNextListeners;
    stl::IntrusiveList focusPanePreviousListeners;
    // Pane context-menu offers, claimed by the platform chrome (macOS
    // today); empty on platforms without one, where a right-click keeps
    // its terminal meaning.
    stl::IntrusiveList contextMenuListeners;
};
