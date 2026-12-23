/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include "session.h"
#include "window_ui.h"

#include "pty.h"
#include "brand.h"
#include "options.h"
#include "composer.h"
#include "debug_trace.h"
#include "pane_layout.h"
#include "input_bindings.h"

#include <lib/vterm/vterm.h>
#include <lib/vterm/listener.h>
#include <lib/vterm/vt_geometry.h>
#include <lib/vterm/input_handler.h>

#include <std/ios/sys.h>
#include <std/sys/throw.h>
#include <std/alg/minmax.h>
#include <std/lib/buffer.h>
#include <std/lib/vector.h>
#include <std/thr/runable.h>
#include <std/mem/obj_pool.h>

#include <stdio.h>
#include <plt/fiber.h>
#include <plt/poller.h>
#include <plt/window.h>
#include <plt/platform.h>
#include <plt/loop_wake.h>

using namespace stl;

namespace {
    struct SessionSetImpl;

    // How often the reaper re-checks a grave whose cells are still retained
    // by the renderer while the successor's full expose is in flight.
    constexpr u64 gravePollUs = 10'000;

    // One node per terminal action, owned by the set and living as long as
    // it does. They never move, so an action cannot end up pointing at a
    // terminal that has stopped being the active one.
    struct CallSessionAction final: public Listener {
        CallSessionAction(SessionSetImpl* parent, InputActions action);

        void onListen(void*) override;

        SessionSetImpl* parent;
        InputActions action;
    };

    // The set is the one resize listener however many panes there are:
    // a per-terminal registration could never leave composer's lists when
    // its session died, and background panes still have to track the
    // window to be right when they come back.
    struct CallSessionsResize final: public Listener {
        explicit CallSessionsResize(SessionSetImpl* parent);

        void onListen(void*) override;

        SessionSetImpl* parent;
    };

    struct CallSessionsLayoutChanged final: public Listener {
        explicit CallSessionsLayoutChanged(SessionSetImpl* parent);
        void onListen(void*) override;
        SessionSetImpl* parent;
    };

    struct CallSessionsFontChanged final: public Listener {
        explicit CallSessionsFontChanged(SessionSetImpl* parent);

        void onListen(void*) override;

        SessionSetImpl* parent;
    };

    struct CallSessionsConfigChanged final: public Listener {
        explicit CallSessionsConfigChanged(SessionSetImpl* parent);

        void onListen(void*) override;

        SessionSetImpl* parent;
    };

    struct CallTitleChanged final: public Listener {
        explicit CallTitleChanged(SessionSetImpl* parent);

        void onListen(void* argument) override;

        SessionSetImpl* parent;
    };

    struct ReapBody final: public Runable {
        explicit ReapBody(SessionSetImpl* parent);

        void run() override;

        SessionSetImpl* parent;
    };

    struct PtyReadBody final: public Runable {
        PtyReadBody(SessionSetImpl* parent, u64 sessionId, PtyHandle& handle, Vterm& terminal);

        void run() override;

        SessionSetImpl* parent;
        u64 sessionId;
        PtyHandle* handle;
        Vterm* terminal;
    };

    struct PtyEofReady final: public plt::TimerCallback {
        explicit PtyEofReady(SessionSetImpl* parent);

        void ready() override;

        SessionSetImpl* parent;
    };

    // The window's single input handler. A terminal never joins the
    // router's chain: membership would then be what selects the active
    // one, which is exactly the coupling this removes.
    struct SessionSetImpl final: public SessionSet, public InputHandler {
        explicit SessionSetImpl(Composer& composer);
        ~SessionSetImpl() noexcept;

        Vterm* activeTerminal() const override;
        size_t visiblePaneCount() const override;
        bool visiblePane(size_t index, VisiblePane& out) const override;
        size_t count() const override;
        size_t activeIndex() const override;
        u64 tabId(size_t index) const override {
            return index < count_ ? tabs[index].id : 0;
        }
        StringView title(size_t index) const override;
        StringView manualTitle(size_t index) const override {
            return index < count_ && tabs[index].rename ? StringView(*tabs[index].rename) : StringView{};
        }
        bool key(const plt::KeyInput& input) override;
        bool text(const plt::TextInput& input) override;
        bool pointerMotion(const plt::PointerMotionInput& input) override;
        bool pointerButton(const plt::PointerButtonInput& input) override;
        bool scroll(const plt::ScrollInput& input) override;
        void focus(bool focused) override;
        void pointerPresence(bool present) override;
        void flush() override;

        struct Pane {
            Vterm* terminal = nullptr;
            PtyHandle* handle = nullptr;
            u64 id = 0;
            // Everything the terminal is - the handle, fibers, screens -
            // dies when this arena does. The pane's geometry lives here
            // too: the terminal holds it by reference for its whole life.
            stl::ObjPool* arena = nullptr;
            VtGeometry* geometry = nullptr;
            // The pane's last published title, arena-owned so the record
            // stays trivially copyable when slots shift.
            stl::Buffer* title = nullptr;
            // The pane's rectangle in window cells, committed by
            // applyLayout() whenever the tree or the window changes.
            u16 cellX = 0;
            u16 cellY = 0;
            u16 cellCols = 0;
            u16 cellRows = 0;
            // Set by applyLayout when the pane moved without resizing:
            // its terminal's grid did not change, so windowResized()
            // alone would emit no rows for the new placement.
            bool originMoved = false;

            bool visible() const {
                return cellCols != 0 && cellRows != 0;
            }
        };

        // Only live slots own their tab storage. Terminal arenas are
        // separate because retained cells can outlive the tab.
        struct Tab {
            u64 id = 0;
            ObjPool* storage = nullptr;
            Pane* panes = nullptr;
            size_t paneCount = 0;
            size_t paneCapacity = 0;
            size_t activePane = 0;
            PaneLayout* layout = nullptr;
            stl::Buffer* title = nullptr;
            // The manual name from renameTab(); empty means the focused
            // pane's title stands.
            stl::Buffer* rename = nullptr;
        };

        struct Grave {
            stl::ObjPool* arena = nullptr;
            Vterm* terminal = nullptr;
        };

        void everyTerminalResized();
        void layoutChanged();
        VtPointerPosition pointerPositionFor(const Pane& pane, int x, int y) const;
        void everyTerminalFontChanged();
        void everyTerminalConfigChanged();
        void titleChanged(const VtermTitleChanged& event);
        void publishWindowTitle(StringView title);
        void syncTabTitle(Tab& tab);
        StringView effectiveTitle(const Tab& tab) const;
        bool renameTab(size_t index, StringView title) override;
        void newSession() override;
        void activate(size_t index) override;
        bool activateNext();
        bool activatePrevious();
        bool selectOrdinal(size_t ordinal);
        bool close(size_t index) override;
        bool closeActive();
        bool prepareContextMenu(int pixelX, int pixelY, int& visibleIndex) override;
        bool splitVertical() override;
        bool splitHorizontal() override;
        bool split(bool vertical);
        bool closeFocusedPane() override;
        bool focusNextPane() override;
        bool focusPreviousPane() override;
        bool focusPane(PaneDirection direction) override;
        void publishSessionsChanged();
        void runReaper();
        void reapReady();
        bool canReap(Vterm* terminal) const;
        void ptyEof(u64 sessionId);
        void closeEndedSessions();
        PtySize ptySizeFor(u16 columns, u16 rows) const;
        PtySize ptySize(const Pane& pane) const;

        Pane spawnPane(u64 id, u16 columns, u16 rows);
        void applyLayout(Tab& tab);
        void applyAllLayouts();
        void presentTab(Tab& tab);
        void presentPane(const Pane& pane, bool focused);
        void hideTab(Tab& tab);
        bool cycleFocus(bool forward);
        void giveFocus(Tab& tab, size_t index);
        bool closePaneAt(size_t tabIndex, size_t paneIndex);
        void recountLive();
        void addPane(Tab& tab, const Pane& pane);
        Tab& activeTab() const;
        Pane& focusedPane(Tab& tab) const;
        int findPane(const Tab& tab, u64 id) const;
        int paneAtPixel(const Tab& tab, int x, int y) const;

        Composer& composer;
        // Storage only: Vector has no erase and is not assignable, so
        // count_ is the live length and closing shifts the tail down.
        Vector<Tab> tabs;
        size_t count_ = 0;
        size_t active_ = 0;
        // Closed panes whose arena is not yet safe to drop; the reaper
        // fiber drains this. Same storage discipline as tabs.
        Vector<Grave> graves;
        size_t graveCount_ = 0;
        plt::Fiber* reaper_ = nullptr;
        Vector<u64> endedSessions;
        u64 nextSessionId_ = 1;
        PtyEofReady eofReady{this};
        plt::LoopWake* eofWake_ = nullptr;
        // Replayed into a pane as it becomes focused, so a pane that was
        // not there when the window gained focus still learns of it.
        // A window is born focused until its system says otherwise, which
        // is also what the first activation used to assume.
        bool focused_ = true;
        bool pointerPresent_ = false;
        bool pointerKnown_ = false;
        int pointerX_ = 0;
        int pointerY_ = 0;
        // The pane a held button press started in: motion and release
        // keep going to it even when the pointer crosses into a sibling.
        u64 dragPaneId_ = 0;
        // A right-click the chrome turned into a context menu: its
        // release is swallowed with the press so the terminal never sees
        // a half gesture.
        bool menuSwallowed_ = false;
        CallSessionAction copyAction{this, InputActions::Copy};
        CallSessionAction pasteAction{this, InputActions::Paste};
        CallSessionAction pastePrimaryAction{this, InputActions::PastePrimary};
        CallSessionAction pageUpAction{this, InputActions::PageUp};
        CallSessionAction pageDownAction{this, InputActions::PageDown};
        CallSessionAction clearAction{this, InputActions::Clear};
        CallSessionsResize resizeAction{this};
        CallSessionsLayoutChanged layoutChangedAction{this};
        CallSessionsFontChanged fontChangedAction{this};
        CallSessionsConfigChanged configChangedAction{this};
        CallTitleChanged titleChangedAction{this};
        CallSessionAction newTabAction{this, InputActions::NewTab};
        CallSessionAction closeTabAction{this, InputActions::CloseTab};
        CallSessionAction prevTabAction{this, InputActions::PrevTab};
        CallSessionAction nextTabAction{this, InputActions::NextTab};
        CallSessionAction selectTabActions[9]{
            {this, InputActions::SelectTab1},
            {this, InputActions::SelectTab2},
            {this, InputActions::SelectTab3},
            {this, InputActions::SelectTab4},
            {this, InputActions::SelectTab5},
            {this, InputActions::SelectTab6},
            {this, InputActions::SelectTab7},
            {this, InputActions::SelectTab8},
            {this, InputActions::SelectTab9},
        };
        CallSessionAction wordLeftAction{this, InputActions::WordLeft};
        CallSessionAction wordRightAction{this, InputActions::WordRight};
        CallSessionAction lineStartAction{this, InputActions::LineStart};
        CallSessionAction lineEndAction{this, InputActions::LineEnd};
        CallSessionAction killLineAction{this, InputActions::KillLine};
        CallSessionAction eraseWordAction{this, InputActions::EraseWord};
        CallSessionAction splitVerticalAction{this, InputActions::SplitVertical};
        CallSessionAction splitHorizontalAction{this, InputActions::SplitHorizontal};
        CallSessionAction closePaneAction{this, InputActions::ClosePane};
        CallSessionAction focusPaneLeftAction{this, InputActions::FocusPaneLeft};
        CallSessionAction focusPaneRightAction{this, InputActions::FocusPaneRight};
        CallSessionAction focusPaneUpAction{this, InputActions::FocusPaneUp};
        CallSessionAction focusPaneDownAction{this, InputActions::FocusPaneDown};
        CallSessionAction focusPaneNextAction{this, InputActions::FocusPaneNext};
        CallSessionAction focusPanePreviousAction{this, InputActions::FocusPanePrevious};
        ReapBody reapBody{this};
    };
}

CallSessionAction::CallSessionAction(SessionSetImpl* parent_, InputActions action_)
    : parent(parent_)
    , action(action_)
{
}

CallSessionsResize::CallSessionsResize(SessionSetImpl* parent_)
    : parent(parent_)
{
}

void CallSessionsResize::onListen(void*) {
    parent->everyTerminalResized();
}

CallSessionsFontChanged::CallSessionsFontChanged(SessionSetImpl* parent_)
    : parent(parent_)
{
}

void CallSessionsFontChanged::onListen(void*) {
    parent->everyTerminalFontChanged();
}

CallSessionsConfigChanged::CallSessionsConfigChanged(SessionSetImpl* parent_)
    : parent(parent_)
{
}

void CallSessionsConfigChanged::onListen(void*) {
    parent->everyTerminalConfigChanged();
}

CallTitleChanged::CallTitleChanged(SessionSetImpl* parent_)
    : parent(parent_)
{
}

void CallTitleChanged::onListen(void* argument) {
    parent->titleChanged(*static_cast<VtermTitleChanged*>(argument));
}

ReapBody::ReapBody(SessionSetImpl* parent_)
    : parent(parent_)
{
}

PtyReadBody::PtyReadBody(SessionSetImpl* parent_, u64 sessionId_, PtyHandle& handle_, Vterm& terminal_)
    : parent(parent_)
    , sessionId(sessionId_)
    , handle(&handle_)
    , terminal(&terminal_)
{
}

void PtyReadBody::run() {
    // A batch of drain blocks lands in the parser under one bookkeeping
    // wrap; the yield keeps frames and input interleaved with a flooding
    // child while the drain thread keeps the kernel busy.
    constexpr size_t batchLimit = 32;
    constexpr size_t sliceSize = 256 * 1024;
    StringView slices[batchLimit];
    size_t inSlice = 0;
    for (;;) {
        PtyHandle::Chunk* const chunks = handle->acquire();
        if (chunks == nullptr) {
            parent->ptyEof(sessionId);
            return;
        }
        PtyHandle::Chunk* chunk = chunks;
        while (chunk != nullptr) {
            size_t count = 0;
            while (chunk != nullptr && count < batchLimit) {
                slices[count] = chunk->chunk();
                inSlice += slices[count].length();
                ++count;
                chunk = chunk->next();
            }
            terminal->feedPty(slices, count);
            if (inSlice >= sliceSize) {
                inSlice = 0;
                parent->composer.platform->scheduler()->yield();
            }
        }
        handle->release(chunks);
    }
}

PtyEofReady::PtyEofReady(SessionSetImpl* parent_)
    : parent(parent_)
{
}

void PtyEofReady::ready() {
    parent->closeEndedSessions();
}

void ReapBody::run() {
    parent->runReaper();
}

SessionSetImpl::SessionSetImpl(Composer& composer_)
    : composer(composer_)
{
}

SessionSetImpl::~SessionSetImpl() noexcept {
    for (size_t at = 0; at < count_; ++at) {
        Tab& tab = tabs.mut(at);
        for (size_t paneAt = 0; paneAt < tab.paneCount; ++paneAt) {
            delete tab.panes[paneAt].arena;
        }
        delete tab.storage;
    }
    for (size_t at = 0; at < graveCount_; ++at) {
        delete graves[at].arena;
    }
    // Closing the last tab keeps its record (and storage) so the renderer
    // can still reach the dead terminals until teardown; count_ is zero
    // then and tabs[0] is that record.
    if (count_ == 0 && tabs.length() != 0 && tabs[0].storage != nullptr) {
        delete tabs[0].storage;
    }
    SessionSet::liveSessions = 0;
}

SessionSetImpl::Tab& SessionSetImpl::activeTab() const {
    return const_cast<Tab&>(tabs[active_]);
}

SessionSetImpl::Pane& SessionSetImpl::focusedPane(Tab& tab) const {
    return tab.panes[tab.activePane];
}

void SessionSetImpl::addPane(Tab& tab, const Pane& pane) {
    if (tab.paneCount == tab.paneCapacity) {
        const size_t capacity = tab.paneCapacity != 0 ? tab.paneCapacity * 2 : 4;
        Pane* const panes = (Pane*)(tab.storage->allocate(capacity * sizeof(Pane)));
        for (size_t at = 0; at < tab.paneCount; ++at) {
            panes[at] = tab.panes[at];
        }
        tab.panes = panes;
        tab.paneCapacity = capacity;
    }
    tab.panes[tab.paneCount++] = pane;
}

int SessionSetImpl::findPane(const Tab& tab, u64 id) const {
    for (size_t at = 0; at < tab.paneCount; ++at) {
        if (tab.panes[at].id == id) {
            return (int)(at);
        }
    }
    return -1;
}

void SessionSetImpl::recountLive() {
    size_t live = 0;
    for (size_t at = 0; at < count_; ++at) {
        live += tabs[at].paneCount;
    }
    SessionSet::liveSessions = (sig_atomic_t)(live);
}

SessionSetImpl::Pane SessionSetImpl::spawnPane(u64 id, u16 columns, u16 rows) {
    ObjPool* const arena = ObjPool::fromMemoryRaw();
    PtyHandle* handle;
    Vterm* terminal;
    VtGeometry* geometry;
    try {
        handle = composer.pty->spawn(*arena, *composer.launch);
        columns = max<u16>(1, columns);
        rows = max<u16>(1, rows);
        geometry = arena->make<VtGeometry>();
        const u16 cellWidth = composer.geometry.cellPixelWidth != 0 ? composer.geometry.cellPixelWidth : 1;
        const u16 cellHeight = composer.geometry.cellPixelHeight != 0 ? composer.geometry.cellPixelHeight : 1;
        geometry->setCellPixelSize(cellWidth, cellHeight);
        geometry->resizeCells(columns, rows, nullptr);
        terminal = Vterm::create(*arena, *geometry, composer.vtConfig, composer.extras, *composer.smallObjects, *composer.scheduler, *composer.host, *handle, composer.vtermTraceFactory);
    } catch (...) {
        delete arena;
        throw;
    }
    Pane pane;
    pane.terminal = terminal;
    pane.handle = handle;
    pane.id = id;
    pane.arena = arena;
    pane.geometry = geometry;
    pane.title = arena->make<Buffer>();
    pane.cellCols = columns;
    pane.cellRows = rows;
    try {
        handle->engage();
        PtyReadBody* const reader = arena->make<PtyReadBody>(this, id, *handle, *terminal);
        // The parser is deep enough that this client fiber needs more than the
        // light leaf-fiber stack.
        composer.platform->scheduler()->create(*arena, *reader, 256 * 1024);
    } catch (...) {
        delete arena;
        throw;
    }
    nextSessionId_ = id + 1;
    return pane;
}

void SessionSetImpl::syncTabTitle(Tab& tab) {
    if (tab.title == nullptr || tab.paneCount == 0) {
        return;
    }
    Buffer* const title = focusedPane(tab).title;
    tab.title->reset();
    if (title != nullptr) {
        tab.title->append(title->data(), title->length());
    }
}

void SessionSetImpl::presentPane(const Pane& pane, bool focused) {
    pane.terminal->activate();
    if (!focused) {
        return;
    }
    // The window's state, replayed. A pane that was not there when the
    // window gained focus or the pointer arrived still has to hear it.
    pane.terminal->focus(focused_);
    pane.terminal->pointerPresence(pointerPresent_);
    if (pointerKnown_) {
        pane.terminal->pointerRepositioned(pointerPositionFor(pane, pointerX_, pointerY_));
    }
}

void SessionSetImpl::presentTab(Tab& tab) {
    for (size_t at = 0; at < tab.paneCount; ++at) {
        presentPane(tab.panes[at], at == tab.activePane);
    }
}

void SessionSetImpl::hideTab(Tab& tab) {
    // Only the focused pane holds input focus to lose; its siblings were
    // blurred when focus last left them.
    if (tab.paneCount != 0) {
        focusedPane(tab).terminal->deactivate();
    }
}

void SessionSetImpl::giveFocus(Tab& tab, size_t index) {
    if (index >= tab.paneCount || index == tab.activePane) {
        return;
    }
    focusedPane(tab).terminal->deactivate();
    tab.activePane = index;
    presentPane(focusedPane(tab), true);
    syncTabTitle(tab);
}

void SessionSetImpl::applyLayout(Tab& tab) {
    if (composer.geometry.cellPixelWidth == 0 || composer.geometry.columns == 0) {
        return;
    }
    Vector<PaneRect> rects;
    tab.layout->layout(composer.geometry.columns, composer.geometry.rows, rects);
    for (size_t at = 0; at < rects.length(); ++at) {
        const int paneAt = findPane(tab, rects[at].paneId);
        if (paneAt < 0) {
            continue;
        }
        Pane& pane = tab.panes[(size_t)(paneAt)];
        pane.originMoved = (pane.cellX != rects[at].x || pane.cellY != rects[at].y) && pane.cellCols == rects[at].columns && pane.cellRows == rects[at].rows;
        pane.cellX = rects[at].x;
        pane.cellY = rects[at].y;
        pane.cellCols = rects[at].columns;
        pane.cellRows = rects[at].rows;
    }
    for (size_t at = 0; at < tab.paneCount; ++at) {
        Pane& pane = tab.panes[at];
        pane.geometry->setCellPixelSize(composer.geometry.cellPixelWidth, composer.geometry.cellPixelHeight);
        pane.geometry->resizeCells(pane.cellCols, pane.cellRows, nullptr);
        pane.terminal->windowResized();
        if (pane.originMoved) {
            pane.originMoved = false;
            pane.terminal->activate();
        }
        pane.handle->resize(ptySize(pane));
        debugTraceTerminal(composer, StringView(u8"resized"), *pane.terminal);
    }
    if (!focusedPane(tab).visible()) {
        for (size_t at = 0; at < tab.paneCount; ++at) {
            if (!tab.panes[at].visible()) {
                continue;
            }
            if (&tab == &activeTab()) {
                giveFocus(tab, at);
            } else {
                tab.activePane = at;
                syncTabTitle(tab);
                publishSessionsChanged();
            }
            break;
        }
    }
}

void SessionSetImpl::applyAllLayouts() {
    for (size_t at = 0; at < count_; ++at) {
        applyLayout(tabs.mut(at));
    }
}

void SessionSetImpl::newSession() {
    const u16 columns = composer.geometry.columns != 0 ? composer.geometry.columns : 1;
    const u16 rows = composer.geometry.rows != 0 ? composer.geometry.rows : 1;
    Pane pane = spawnPane(nextSessionId_, columns, rows);
    Tab tab;
    tab.id = pane.id;
    try {
        tab.storage = ObjPool::fromMemoryRaw();
        tab.layout = tab.storage->make<PaneLayout>();
        tab.title = tab.storage->make<Buffer>();
        tab.rename = tab.storage->make<Buffer>();
        tab.layout->init(pane.id);
        addPane(tab, pane);
        if (count_ < tabs.length()) {
            tabs.mut(count_) = tab;
        } else {
            tabs.pushBack(tab);
        }
    } catch (...) {
        delete tab.storage;
        delete pane.arena;
        throw;
    }
    const size_t index = count_++;
    Tab& stored = tabs.mut(index);
    recountLive();
    applyLayout(stored);
    activate(index);
    if (composer.window != nullptr) {
        composer.window->requestFrame();
    }
    if (composer.opts->vt.verbose) {
        fprintf(stderr, "%s: session: opened, %zu total\n", composer.brand->identifierCString(), count_);
    }
}

bool SessionSetImpl::close(size_t index) {
    if (index >= count_) {
        return count_ != 0;
    }
    Tab& tab = tabs.mut(index);
    const bool wasActive = index == active_;
    for (size_t at = 0; at < tab.paneCount; ++at) {
        Pane& pane = tab.panes[at];
        // The terminal leaves the input chain before its slot is reused, or
        // the chain keeps a node pointing at a record that has moved.
        pane.terminal->deactivate();
        const Grave grave{pane.arena, pane.terminal};
        if (graveCount_ < graves.length()) {
            graves.mut(graveCount_) = grave;
        } else {
            graves.pushBack(grave);
        }
        ++graveCount_;
    }
    // Shutdown can still dispatch input through activeTab() until
    // teardown. Preserve the last record alongside its terminal.
    if (count_ > 1) {
        delete tab.storage;
    }
    for (size_t at = index; at + 1 < count_; ++at) {
        tabs.mut(at) = tabs[at + 1];
    }
    --count_;
    if (count_ != 0) {
        tabs.mut(count_) = Tab{};
    }
    recountLive();
    dragPaneId_ = 0;
    if (count_ == 0) {
        // The window is closing with this last tab; the renderer keeps
        // presenting the dead terminals until then, so their arenas must
        // not drop. SessionSet retains them until its own teardown.
        publishSessionsChanged();
        return false;
    }
    if (wasActive) {
        active_ = index < count_ ? index : count_ - 1;
        presentTab(tabs.mut(active_));
    } else if (index < active_) {
        --active_;
    }
    publishSessionsChanged();
    if (reaper_ != nullptr) {
        reaper_->wake();
    }
    return true;
}

bool SessionSetImpl::closePaneAt(size_t tabIndex, size_t paneIndex) {
    if (tabIndex >= count_) {
        return false;
    }
    Tab& tab = tabs.mut(tabIndex);
    if (paneIndex >= tab.paneCount || tab.paneCount < 2) {
        return false;
    }
    Pane& pane = tab.panes[paneIndex];
    pane.terminal->deactivate();
    const Grave grave{pane.arena, pane.terminal};
    if (graveCount_ < graves.length()) {
        graves.mut(graveCount_) = grave;
    } else {
        graves.pushBack(grave);
    }
    ++graveCount_;
    const u64 closedId = pane.id;
    tab.layout->remove(closedId);
    for (size_t at = paneIndex; at + 1 < tab.paneCount; ++at) {
        tab.panes[at] = tab.panes[at + 1];
    }
    --tab.paneCount;
    recountLive();
    if (dragPaneId_ == closedId) {
        dragPaneId_ = 0;
    }
    const bool wasFocused = paneIndex == tab.activePane;
    if (paneIndex < tab.activePane || (wasFocused && paneIndex >= tab.paneCount)) {
        tab.activePane = paneIndex < tab.activePane ? tab.activePane - 1 : tab.paneCount - 1;
    }
    applyLayout(tab);
    if (wasFocused) {
        syncTabTitle(tab);
    }
    if (tabIndex == active_) {
        // Every survivor re-exposes in full: closing a pane shifts the
        // survivors' visible indices, and a survivor that lands on the
        // closed pane's rectangle at its new index kept both its origin
        // and its size, so applyLayout alone would emit no rows for it
        // (its terminal did not resize, and it did not move). Without
        // the expose the renderer would keep presenting the previous
        // occupant's retained cells in that slot.
        for (size_t at = 0; at < tab.paneCount; ++at) {
            presentPane(tab.panes[at], at == tab.activePane);
        }
        if (wasFocused) {
            publishWindowTitle(StringView(*focusedPane(tab).title));
        }
    }
    publishSessionsChanged();
    if (reaper_ != nullptr) {
        reaper_->wake();
    }
    return true;
}

void SessionSetImpl::activate(size_t index) {
    if (index >= count_) {
        return;
    }
    if (index != active_ && count_ != 0) {
        hideTab(tabs.mut(active_));
    }
    active_ = index;
    presentTab(tabs.mut(index));
    if (composer.opts->vt.verbose) {
        fprintf(stderr, "%s: session: activated %zu of %zu\n", composer.brand->identifierCString(), index + 1, count_);
    }
    // Every mutation of the tab model funnels through here (opening and
    // closing both end in an activation), so this is the one commit
    // point the chrome listens to.
    publishSessionsChanged();
}

bool SessionSetImpl::closeActive() {
    return closeFocusedPane();
}

bool SessionSetImpl::prepareContextMenu(int pixelX, int pixelY, int& visibleIndex) {
    if (count_ == 0) {
        return false;
    }
    Tab& tab = activeTab();
    int target = paneAtPixel(tab, pixelX, pixelY);
    if (target < 0) {
        target = (int)(tab.activePane);
    }
    Pane& pane = tab.panes[(size_t)(target)];
    // Decide before moving focus. A gesture the terminal keeps - an
    // application that took the mouse, or a pane collapsed to nothing -
    // still delivers the press to the pane under the point, but must not
    // re-target the tab's focus and title as a side effect.
    if (!pane.visible()) {
        return false;
    }
    if (pane.terminal->state().mouseTracking != MouseTrackingMode::Disabled) {
        return false;
    }
    if ((size_t)(target) != tab.activePane) {
        giveFocus(tab, (size_t)(target));
        publishWindowTitle(StringView(*focusedPane(tab).title));
        publishSessionsChanged();
    }
    visibleIndex = 0;
    for (size_t at = 0; at < (size_t)(target); ++at) {
        visibleIndex += tab.panes[at].visible() ? 1 : 0;
    }
    return true;
}

bool SessionSetImpl::split(bool vertical) {
    if (count_ == 0) {
        return false;
    }
    Tab& tab = activeTab();
    Pane& current = focusedPane(tab);
    const u16 axis = vertical ? current.cellCols : current.cellRows;
    if (axis < 2 * PaneLayout::minimumCells + 1) {
        return false;
    }
    const u64 newId = nextSessionId_;
    if (!tab.layout->split(current.id, vertical, newId, axis)) {
        return false;
    }
    Vector<PaneRect> rects;
    tab.layout->layout(composer.geometry.columns, composer.geometry.rows, rects);
    u16 newCols = 1;
    u16 newRows = 1;
    for (size_t at = 0; at < rects.length(); ++at) {
        if (rects[at].paneId == newId) {
            newCols = rects[at].columns;
            newRows = rects[at].rows;
        }
    }
    Pane pane;
    try {
        pane = spawnPane(newId, newCols, newRows);
        addPane(tab, pane);
    } catch (...) {
        // The tree is the only state the failed spawn touched; undo the
        // split and every pane keeps the geometry it had. A pane whose
        // spawn succeeded but whose commit failed owns the arena the
        // rollback must drop.
        tab.layout->remove(newId);
        if (pane.arena != nullptr) {
            delete pane.arena;
        }
        throw;
    }
    recountLive();
    applyLayout(tab);
    giveFocus(tab, tab.paneCount - 1);
    publishWindowTitle(StringView(*focusedPane(tab).title));
    publishSessionsChanged();
    if (composer.window != nullptr) {
        composer.window->requestFrame();
    }
    if (composer.opts->vt.verbose) {
        fprintf(stderr, "%s: session: pane split, %zu panes in tab %zu\n", composer.brand->identifierCString(), tab.paneCount, active_ + 1);
    }
    return true;
}

bool SessionSetImpl::splitVertical() {
    return split(true);
}

bool SessionSetImpl::splitHorizontal() {
    return split(false);
}

bool SessionSetImpl::closeFocusedPane() {
    if (count_ == 0) {
        return false;
    }
    Tab& tab = activeTab();
    if (tab.paneCount > 1) {
        closePaneAt(active_, tab.activePane);
        return true;
    }
    return close(active_);
}

bool SessionSetImpl::focusNextPane() {
    return cycleFocus(true);
}

bool SessionSetImpl::focusPreviousPane() {
    return cycleFocus(false);
}

bool SessionSetImpl::cycleFocus(bool forward) {
    if (count_ == 0) {
        return false;
    }
    Tab& tab = activeTab();
    const size_t step = forward ? 1 : tab.paneCount - 1;
    size_t index = tab.activePane;
    while ((index = (index + step) % tab.paneCount) != tab.activePane) {
        if (tab.panes[index].visible()) {
            giveFocus(tab, index);
            publishWindowTitle(StringView(*focusedPane(tab).title));
            publishSessionsChanged();
            return true;
        }
    }
    return false;
}

bool SessionSetImpl::focusPane(PaneDirection direction) {
    if (count_ == 0) {
        return false;
    }
    Tab& tab = activeTab();
    if (tab.paneCount < 2) {
        return false;
    }
    const Pane& current = focusedPane(tab);
    int best = -1;
    i32 bestEdge = 0;
    i32 bestOverlap = -1;
    for (size_t at = 0; at < tab.paneCount; ++at) {
        if (at == tab.activePane || !tab.panes[at].visible()) {
            continue;
        }
        const Pane& pane = tab.panes[at];
        i32 edge = 0;
        i32 overlap = 0;
        bool beyond = false;
        switch (direction) {
            case PaneDirection::Left:
                edge = (i32)(pane.cellX) + (i32)(pane.cellCols);
                beyond = edge < (i32)(current.cellX);
                overlap = min<i32>((i32)(current.cellY) + (i32)(current.cellRows), (i32)(pane.cellY) + (i32)(pane.cellRows)) - max<i32>(current.cellY, pane.cellY);
                break;
            case PaneDirection::Right:
                edge = -(i32)(pane.cellX);
                beyond = (i32)(pane.cellX) > (i32)(current.cellX) + (i32)(current.cellCols);
                overlap = min<i32>((i32)(current.cellY) + (i32)(current.cellRows), (i32)(pane.cellY) + (i32)(pane.cellRows)) - max<i32>(current.cellY, pane.cellY);
                break;
            case PaneDirection::Up:
                edge = (i32)(pane.cellY) + (i32)(pane.cellRows);
                beyond = edge < (i32)(current.cellY);
                overlap = min<i32>((i32)(current.cellX) + (i32)(current.cellCols), (i32)(pane.cellX) + (i32)(pane.cellCols)) - max<i32>(current.cellX, pane.cellX);
                break;
            case PaneDirection::Down:
                edge = -(i32)(pane.cellY);
                beyond = (i32)(pane.cellY) > (i32)(current.cellY) + (i32)(current.cellRows);
                overlap = min<i32>((i32)(current.cellX) + (i32)(current.cellCols), (i32)(pane.cellX) + (i32)(pane.cellCols)) - max<i32>(current.cellX, pane.cellX);
                break;
        }
        if (!beyond || overlap <= 0) {
            continue;
        }
        // Nearest edge wins; the widest shared border breaks ties.
        if (best < 0 || edge > bestEdge || (edge == bestEdge && overlap > bestOverlap)) {
            best = (int)(at);
            bestEdge = edge;
            bestOverlap = overlap;
        }
    }
    if (best < 0) {
        return false;
    }
    giveFocus(tab, (size_t)(best));
    publishWindowTitle(StringView(*focusedPane(tab).title));
    publishSessionsChanged();
    return true;
}

CallSessionsLayoutChanged::CallSessionsLayoutChanged(SessionSetImpl* parent_)
    : parent(parent_)
{
}

void CallSessionsLayoutChanged::onListen(void*) {
    parent->layoutChanged();
}

void SessionSetImpl::layoutChanged() {
    if (count_ == 0) {
        return;
    }
    Tab& tab = activeTab();
    Pane& pane = focusedPane(tab);
    if (pointerKnown_) {
        pane.terminal->pointerRepositioned(pointerPositionFor(pane, pointerX_, pointerY_));
    }
    for (size_t at = 0; at < tab.paneCount; ++at) {
        tab.panes[at].terminal->expose();
    }
}

VtPointerPosition SessionSetImpl::pointerPositionFor(const Pane& pane, int x, int y) const {
    VtPointerPosition position = composer.layout.pointerPosition(x, y);
    position.pixelX -= (int)(pane.cellX) * (int)(composer.geometry.cellPixelWidth);
    position.pixelY -= (int)(pane.cellY) * (int)(composer.geometry.cellPixelHeight);
    return position;
}

int SessionSetImpl::paneAtPixel(const Tab& tab, int x, int y) const {
    const int originX = (int)(composer.layout.originX);
    const int originY = (int)(composer.layout.originY);
    const int cellWidth = (int)(composer.geometry.cellPixelWidth);
    const int cellHeight = (int)(composer.geometry.cellPixelHeight);
    if (cellWidth <= 0 || cellHeight <= 0) {
        return -1;
    }
    for (size_t at = 0; at < tab.paneCount; ++at) {
        const Pane& pane = tab.panes[at];
        const int left = originX + (int)(pane.cellX) * cellWidth;
        const int top = originY + (int)(pane.cellY) * cellHeight;
        if (x >= left && x < left + (int)(pane.cellCols) * cellWidth && y >= top && y < top + (int)(pane.cellRows) * cellHeight) {
            return (int)(at);
        }
    }
    return -1;
}

void SessionSetImpl::everyTerminalResized() {
    // Background panes track the window too: a terminal that resized only
    // on activation would replay its scrollback into wrong geometry.
    applyAllLayouts();
    if (count_ == 0) {
        return;
    }
    // GPU renderers rebuild the whole grid even when rounding leaves
    // one pane unchanged. Redraw alone would supply no rows for it.
    Tab& tab = activeTab();
    for (size_t at = 0; at < tab.paneCount; ++at) {
        tab.panes[at].terminal->presentationInvalidated();
    }
    if (!pointerKnown_) {
        return;
    }
    Pane& pane = focusedPane(tab);
    pane.terminal->pointerRepositioned(pointerPositionFor(pane, pointerX_, pointerY_));
}

void SessionSetImpl::everyTerminalFontChanged() {
    for (size_t tabAt = 0; tabAt < count_; ++tabAt) {
        Tab& tab = tabs.mut(tabAt);
        for (size_t at = 0; at < tab.paneCount; ++at) {
            Pane& pane = tab.panes[at];
            if (composer.geometry.cellPixelWidth != 0) {
                pane.geometry->setCellPixelSize(composer.geometry.cellPixelWidth, composer.geometry.cellPixelHeight);
                pane.geometry->resizeCells(pane.cellCols, pane.cellRows, nullptr);
            }
            pane.terminal->presentationInvalidated();
            debugTraceTerminal(composer, StringView(u8"font-invalidated"), *pane.terminal);
        }
    }
}

void SessionSetImpl::everyTerminalConfigChanged() {
    for (size_t tabAt = 0; tabAt < count_; ++tabAt) {
        Tab& tab = tabs.mut(tabAt);
        for (size_t at = 0; at < tab.paneCount; ++at) {
            try {
                tab.panes[at].terminal->configChanged();
            } catch (...) {
                // configChanged() allocates before it touches terminal state,
                // so a failure keeps this terminal on its previous
                // materialization without robbing the other panes of the
                // reload.
            }
        }
    }
}

void SessionSetImpl::titleChanged(const VtermTitleChanged& event) {
    // Every pane's label follows its own terminal; a tab's published
    // label follows whichever of its panes is focused.
    for (size_t tabAt = 0; tabAt < count_; ++tabAt) {
        Tab& tab = tabs.mut(tabAt);
        for (size_t at = 0; at < tab.paneCount; ++at) {
            Pane& pane = tab.panes[at];
            if (pane.terminal != event.source || pane.title == nullptr) {
                continue;
            }
            pane.title->reset();
            pane.title->append(event.title.data(), event.title.length());
            if (at == tab.activePane) {
                syncTabTitle(tab);
                publishSessionsChanged();
            }
            // SessionSet owns visibility: a background title is retained
            // by its pane but cannot replace the active tab's chrome.
            if (tabAt == active_ && at == tab.activePane) {
                publishWindowTitle(effectiveTitle(tab));
            }
            return;
        }
    }
}

void SessionSetImpl::publishWindowTitle(StringView title) {
    if (composer.window == nullptr) {
        return;
    }
    // A manual tab name wins over whatever title the pane published.
    if (count_ != 0) {
        const Tab& tab = tabs[active_];
        if (tab.rename != nullptr && tab.rename->length() != 0) {
            title = StringView(*tab.rename);
        }
    }
    composer.window->requestTitle(title);
}

void SessionSetImpl::runReaper() {
    plt::Fiber* const self = composer.platform->scheduler()->current();
    for (;;) {
        if (graveCount_ == 0 || count_ == 0) {
            // With no successor there can be no exposing frame that makes
            // the last terminal safe to reap. SessionSet teardown owns all
            // remaining graves.
            self->park();
            continue;
        }
        reapReady();
        if (graveCount_ != 0) {
            self->parkFor(gravePollUs);
        }
    }
}

void SessionSetImpl::reapReady() {
    size_t kept = 0;
    for (size_t at = 0; at < graveCount_; ++at) {
        const Grave grave = graves[at];
        if (canReap(grave.terminal)) {
            // Runs ~VtermImpl: the timer fibers are released off their
            // parked deadlines and the arena drops the whole terminal.
            delete grave.arena;
        } else {
            graves.mut(kept) = grave;
            ++kept;
        }
    }
    graveCount_ = kept;
}

bool SessionSetImpl::canReap(Vterm* terminal) const {
    (void)(terminal);
    // The renderer sheds the dead terminal's retained cells only when it
    // consumes the successor's full expose; until that frame lands, its
    // cell pointers still reach into the arena.
    if (composer.renderer != nullptr && count_ != 0) {
        const Tab& tab = tabs[active_];
        for (size_t at = 0; at < tab.paneCount; ++at) {
            // Zero-size panes are not presented (see visiblePane()), so
            // their presentation never drains; waiting on them would
            // strand every grave until teardown.
            if (tab.panes[at].cellCols == 0 || tab.panes[at].cellRows == 0) {
                continue;
            }
            if (tab.panes[at].terminal->presentationChanged()) {
                return false;
            }
        }
    }
    return true;
}

PtySize SessionSetImpl::ptySizeFor(u16 columns, u16 rows) const {
    return {
        .columns = columns,
        .rows = rows,
        .pixelWidth = (u32)(columns)*composer.geometry.cellPixelWidth,
        .pixelHeight = (u32)(rows)*composer.geometry.cellPixelHeight,
    };
}

PtySize SessionSetImpl::ptySize(const Pane& pane) const {
    // A collapsed pane keeps a clamped grid (VtGeometry::resizeCells floors
    // at one cell), so its child must hear the same clamped size. Reporting
    // the window-wide grid here would tell a full-screen application it owns
    // columns it never renders into.
    const u16 columns = pane.cellCols != 0 ? pane.cellCols : 1;
    const u16 rows = pane.cellRows != 0 ? pane.cellRows : 1;
    return ptySizeFor(columns, rows);
}

void SessionSetImpl::ptyEof(u64 sessionId) {
    endedSessions.pushBack(sessionId);
    eofWake_->signal();
}

void SessionSetImpl::closeEndedSessions() {
    for (size_t ended = 0; ended < endedSessions.length(); ++ended) {
        bool handled = false;
        for (size_t tabAt = 0; tabAt < count_ && !handled; ++tabAt) {
            Tab& tab = tabs.mut(tabAt);
            const int paneAt = findPane(tab, endedSessions[ended]);
            if (paneAt < 0) {
                continue;
            }
            bool remains = true;
            if (tab.paneCount > 1) {
                closePaneAt(tabAt, (size_t)(paneAt));
            } else {
                remains = close(tabAt);
            }
            if (composer.window != nullptr) {
                if (remains) {
                    composer.window->requestFrame();
                } else {
                    composer.window->requestClose();
                }
            }
            handled = true;
        }
    }
    endedSessions.clear();
}

volatile sig_atomic_t SessionSet::liveSessions = 0;

SessionSet* SessionSet::create(Composer& composer) {
    SessionSetImpl* const sessions = composer.pool->make<SessionSetImpl>(composer);
    composer.sessions = sessions;
    // Behind InputBindings, which must keep first refusal on the chords.
    composer.inputHandlers.pushBack(sessions);
    composer.copyListeners.pushBack(&sessions->copyAction);
    composer.pasteListeners.pushBack(&sessions->pasteAction);
    composer.pastePrimaryListeners.pushBack(&sessions->pastePrimaryAction);
    composer.pageUpListeners.pushBack(&sessions->pageUpAction);
    composer.pageDownListeners.pushBack(&sessions->pageDownAction);
    composer.clearListeners.pushBack(&sessions->clearAction);
    composer.wordLeftListeners.pushBack(&sessions->wordLeftAction);
    composer.wordRightListeners.pushBack(&sessions->wordRightAction);
    composer.lineStartListeners.pushBack(&sessions->lineStartAction);
    composer.lineEndListeners.pushBack(&sessions->lineEndAction);
    composer.killLineListeners.pushBack(&sessions->killLineAction);
    composer.eraseWordListeners.pushBack(&sessions->eraseWordAction);
    composer.newTabListeners.pushBack(&sessions->newTabAction);
    composer.closeTabListeners.pushBack(&sessions->closeTabAction);
    composer.prevTabListeners.pushBack(&sessions->prevTabAction);
    composer.nextTabListeners.pushBack(&sessions->nextTabAction);
    for (unsigned at = 0; at < 9; ++at) {
        composer.selectTabListeners[at].pushBack(&sessions->selectTabActions[at]);
    }
    composer.splitVerticalListeners.pushBack(&sessions->splitVerticalAction);
    composer.splitHorizontalListeners.pushBack(&sessions->splitHorizontalAction);
    composer.closePaneListeners.pushBack(&sessions->closePaneAction);
    composer.focusPaneLeftListeners.pushBack(&sessions->focusPaneLeftAction);
    composer.focusPaneRightListeners.pushBack(&sessions->focusPaneRightAction);
    composer.focusPaneUpListeners.pushBack(&sessions->focusPaneUpAction);
    composer.focusPaneDownListeners.pushBack(&sessions->focusPaneDownAction);
    composer.focusPaneNextListeners.pushBack(&sessions->focusPaneNextAction);
    composer.focusPanePreviousListeners.pushBack(&sessions->focusPanePreviousAction);
    composer.resizedListeners.pushBack(&sessions->resizeAction);
    composer.layoutChangedListeners.pushBack(&sessions->layoutChangedAction);
    composer.fontChangedListeners.pushBack(&sessions->fontChangedAction);
    composer.configChangedListeners.pushBack(&sessions->configChangedAction);
    composer.titleChangedListeners.pushBack(&sessions->titleChangedAction);
    sessions->reaper_ = composer.platform->scheduler()->create(*composer.pool, sessions->reapBody);
    sessions->eofWake_ = composer.platform->createLoopWake(*composer.pool, sessions->eofReady);
    sessions->newSession();
    return sessions;
}

bool SessionSetImpl::activateNext() {
    if (count_ < 2) {
        return false;
    }
    activate((active_ + 1) % count_);
    return true;
}

bool SessionSetImpl::activatePrevious() {
    if (count_ < 2) {
        return false;
    }
    activate(active_ == 0 ? count_ - 1 : active_ - 1);
    return true;
}

bool SessionSetImpl::selectOrdinal(size_t ordinal) {
    if (count_ == 0) {
        return false;
    }
    // The ninth chord means "the last tab", iTerm style.
    const size_t index = ordinal == 8 ? count_ - 1 : ordinal;
    if (index >= count_ || index == active_) {
        return false;
    }
    activate(index);
    return true;
}

size_t SessionSetImpl::count() const {
    return count_;
}

size_t SessionSetImpl::activeIndex() const {
    return active_;
}

StringView SessionSetImpl::effectiveTitle(const Tab& tab) const {
    if (tab.rename != nullptr && tab.rename->length() != 0) {
        return StringView(*tab.rename);
    }
    return tab.title != nullptr ? StringView(*tab.title) : StringView{};
}

bool SessionSetImpl::renameTab(size_t index, StringView title) {
    if (index >= count_) {
        return false;
    }
    Tab& tab = tabs.mut(index);
    if (tab.rename == nullptr) {
        return false;
    }
    tab.rename->reset();
    tab.rename->append(title.data(), title.length());
    publishSessionsChanged();
    if (index == active_) {
        publishWindowTitle(effectiveTitle(tab));
    }
    if (composer.window != nullptr) {
        composer.window->requestFrame();
    }
    return true;
}

StringView SessionSetImpl::title(size_t index) const {
    if (index >= count_) {
        return {};
    }
    return effectiveTitle(tabs[index]);
}

void SessionSetImpl::publishSessionsChanged() {
    for (IntrusiveNode* node = composer.sessionsChangedListeners.mutFront(); node != composer.sessionsChangedListeners.mutEnd();) {
        Listener* const listener = static_cast<Listener*>(node);
        node = node->next;
        listener->onListen();
    }
}

Vterm* SessionSetImpl::activeTerminal() const {
    // There is no "no sessions" state to represent: the window opens its
    // first session before its loop starts and dies the moment the last
    // one closes. Closing never shrinks the storage, so even the twilight
    // frames between that close and the exit still have their terminal.
    const Tab& tab = tabs[active_];
    return tab.panes[tab.activePane].terminal;
}

size_t SessionSetImpl::visiblePaneCount() const {
    if (count_ == 0) {
        return 0;
    }
    // A window shrunk below the tree's minimums can leave a pane with a
    // zero rectangle; it has no cells to present until the window grows
    // back, and presenting it would hand renderers a 0-row update its
    // (clamped) terminal cannot match.
    const Tab& tab = tabs[active_];
    size_t visible = 0;
    for (size_t at = 0; at < tab.paneCount; ++at) {
        visible += tab.panes[at].visible() ? 1 : 0;
    }
    return visible;
}

bool SessionSetImpl::visiblePane(size_t index, VisiblePane& out) const {
    if (count_ == 0) {
        return false;
    }
    const Tab& tab = tabs[active_];
    for (size_t at = 0; at < tab.paneCount; ++at) {
        const Pane& pane = tab.panes[at];
        if (!pane.visible()) {
            continue;
        }
        if (index == 0) {
            out.terminal = pane.terminal;
            out.id = pane.id;
            out.columns = pane.cellCols;
            out.rows = pane.cellRows;
            out.cellX = pane.cellX;
            out.cellY = pane.cellY;
            out.focused = at == tab.activePane;
            return true;
        }
        --index;
    }
    return false;
}

void CallSessionAction::onListen(void*) {
    Vterm* const terminal = parent->activeTerminal();
    switch (action) {
        case InputActions::Copy:
            terminal->copy();
            break;
        case InputActions::Paste:
            terminal->paste(false);
            break;
        case InputActions::PastePrimary:
            terminal->paste(true);
            break;
        case InputActions::PageUp:
            terminal->pageUp();
            break;
        case InputActions::PageDown:
            terminal->pageDown();
            break;
        case InputActions::Clear:
            terminal->clear();
            break;
        case InputActions::WordLeft:
            terminal->sendBytes(StringView(u8"\033b"), true);
            break;
        case InputActions::WordRight:
            terminal->sendBytes(StringView(u8"\033f"), true);
            break;
        case InputActions::LineStart:
            terminal->sendBytes(StringView(u8"\x01"), true);
            break;
        case InputActions::LineEnd:
            terminal->sendBytes(StringView(u8"\x05"), true);
            break;
        case InputActions::KillLine:
            terminal->sendBytes(StringView(u8"\x15"), true);
            break;
        case InputActions::EraseWord:
            terminal->sendBytes(StringView(u8"\x1b\x7f"), true);
            break;
        case InputActions::NewTab:
            try {
                parent->newSession();
            } catch (Exception& error) {
                sysE << StringView(u8"Warning: cannot open a new tab: ") << error.description() << endL;
            }
            break;
        case InputActions::CloseTab:
            if (parent->closeActive()) {
                parent->composer.window->requestFrame();
            } else {
                parent->composer.window->requestClose();
            }
            break;
        case InputActions::SplitVertical:
            try {
                parent->splitVertical();
            } catch (Exception& error) {
                sysE << StringView(u8"Warning: cannot split the pane: ") << error.description() << endL;
            }
            break;
        case InputActions::SplitHorizontal:
            try {
                parent->splitHorizontal();
            } catch (Exception& error) {
                sysE << StringView(u8"Warning: cannot split the pane: ") << error.description() << endL;
            }
            break;
        case InputActions::ClosePane:
            if (parent->closeFocusedPane()) {
                parent->composer.window->requestFrame();
            } else {
                parent->composer.window->requestClose();
            }
            break;
        case InputActions::FocusPaneLeft:
            if (parent->focusPane(PaneDirection::Left)) {
                parent->composer.window->requestFrame();
            }
            break;
        case InputActions::FocusPaneRight:
            if (parent->focusPane(PaneDirection::Right)) {
                parent->composer.window->requestFrame();
            }
            break;
        case InputActions::FocusPaneUp:
            if (parent->focusPane(PaneDirection::Up)) {
                parent->composer.window->requestFrame();
            }
            break;
        case InputActions::FocusPaneDown:
            if (parent->focusPane(PaneDirection::Down)) {
                parent->composer.window->requestFrame();
            }
            break;
        case InputActions::FocusPaneNext:
            if (parent->focusNextPane()) {
                parent->composer.window->requestFrame();
            }
            break;
        case InputActions::FocusPanePrevious:
            if (parent->focusPreviousPane()) {
                parent->composer.window->requestFrame();
            }
            break;
        case InputActions::PrevTab:
            if (parent->activatePrevious()) {
                parent->composer.window->requestFrame();
            }
            break;
        case InputActions::NextTab:
            if (parent->activateNext()) {
                parent->composer.window->requestFrame();
            }
            break;
        case InputActions::SelectTab1:
        case InputActions::SelectTab2:
        case InputActions::SelectTab3:
        case InputActions::SelectTab4:
        case InputActions::SelectTab5:
        case InputActions::SelectTab6:
        case InputActions::SelectTab7:
        case InputActions::SelectTab8:
        case InputActions::SelectTab9:
            if (parent->selectOrdinal((size_t)(action) - (size_t)(InputActions::SelectTab1))) {
                parent->composer.window->requestFrame();
            }
            break;
        default:
            break;
    }
}

bool SessionSetImpl::key(const plt::KeyInput& input) {
    return activeTerminal()->key(input);
}

bool SessionSetImpl::text(const plt::TextInput& input) {
    return activeTerminal()->text(input);
}

bool SessionSetImpl::pointerMotion(const plt::PointerMotionInput& input) {
    pointerKnown_ = true;
    pointerX_ = input.pixelX;
    pointerY_ = input.pixelY;
    Tab& tab = activeTab();
    int target = -1;
    if (dragPaneId_ != 0) {
        target = findPane(tab, dragPaneId_);
    }
    if (target < 0) {
        target = paneAtPixel(tab, input.pixelX, input.pixelY);
    }
    if (target < 0) {
        target = (int)(tab.activePane);
    }
    const Pane& pane = tab.panes[(size_t)(target)];
    return pane.terminal->pointerMotion({pointerPositionFor(pane, input.pixelX, input.pixelY), input.modifiers});
}

bool SessionSetImpl::pointerButton(const plt::PointerButtonInput& input) {
    if (composer.windowUi && composer.windowUi->pointerButton(input)) {
        return true;
    }
    pointerKnown_ = true;
    pointerX_ = input.pixelX;
    pointerY_ = input.pixelY;
    Tab& tab = activeTab();
    int target = -1;
    if (input.pressed) {
        target = paneAtPixel(tab, input.pixelX, input.pixelY);
        if (target >= 0 && (size_t)(target) != tab.activePane) {
            // A press in a sibling pane focuses it before the press is
            // delivered, so the new pane sees the whole gesture.
            giveFocus(tab, (size_t)(target));
            publishWindowTitle(StringView(*focusedPane(tab).title));
            publishSessionsChanged();
        }
    }
    if (input.button == plt::PointerButton::Secondary) {
        if (input.pressed) {
            // A right-click opens the pane context menu when the chrome
            // claims it - but never over an application that has taken
            // the mouse, and never with Shift held, which keeps the
            // selection gesture reachable. On macOS the chrome
            // intercepts the real right press before it is delivered
            // here at all, so this walk serves the platforms and tests
            // that present from the delivered press instead.
            // Shift is tested first: prepareContextMenu() focuses the
            // pane under the point, and a selection gesture must not
            // move focus just to be told no menu is coming.
            int visibleIndex = -1;
            const bool offered = (input.modifiers & plt::InputShift) == 0 && prepareContextMenu(input.pixelX, input.pixelY, visibleIndex);
            if (offered) {
                ContextMenuRequest request;
                request.pixelX = input.pixelX;
                request.pixelY = input.pixelY;
                request.paneIndex = visibleIndex;
                for (IntrusiveNode* node = composer.contextMenuListeners.mutFront(); node != composer.contextMenuListeners.mutEnd();) {
                    Listener* const listener = static_cast<Listener*>(node);
                    node = node->next;
                    listener->onListen(&request);
                }
                if (request.handled) {
                    menuSwallowed_ = true;
                    dragPaneId_ = 0;
                    return true;
                }
            }
        } else if (menuSwallowed_) {
            menuSwallowed_ = false;
            return true;
        }
    }
    if (target < 0 && dragPaneId_ != 0) {
        target = findPane(tab, dragPaneId_);
    }
    if (target < 0) {
        target = paneAtPixel(tab, input.pixelX, input.pixelY);
    }
    if (target < 0) {
        target = (int)(tab.activePane);
    }
    if (input.pressed && input.button == plt::PointerButton::Secondary) {
        // This press is reaching the terminal, so no menu swallow is
        // outstanding - a release lost outside the window must not eat
        // this gesture's release.
        menuSwallowed_ = false;
    }
    const Pane& pane = tab.panes[(size_t)(target)];
    const bool delivered = pane.terminal->pointerButton({pointerPositionFor(pane, input.pixelX, input.pixelY), input.button, input.pressed, input.modifiers, input.time});
    if (input.pressed) {
        dragPaneId_ = pane.id;
    } else {
        dragPaneId_ = 0;
    }
    return delivered;
}

bool SessionSetImpl::scroll(const plt::ScrollInput& input) {
    pointerKnown_ = true;
    pointerX_ = input.pixelX;
    pointerY_ = input.pixelY;
    Tab& tab = activeTab();
    int target = paneAtPixel(tab, input.pixelX, input.pixelY);
    if (target < 0) {
        target = (int)(tab.activePane);
    }
    const Pane& pane = tab.panes[(size_t)(target)];
    return pane.terminal->scroll({
        .position = pointerPositionFor(pane, input.pixelX, input.pixelY),
        .x = input.x,
        .y = input.y,
        .modifiers = input.modifiers,
        .phase = input.phase,
        .precise = input.precise,
        .momentum = input.momentum,
        .time = input.time,
        .contentScale = composer.contentScale,
    });
}

void SessionSetImpl::focus(bool focused) {
    focused_ = focused;
    activeTerminal()->focus(focused);
}

void SessionSetImpl::pointerPresence(bool present) {
    pointerPresent_ = present;
    activeTerminal()->pointerPresence(present);
}

void SessionSetImpl::flush() {
    activeTerminal()->flush();
}
