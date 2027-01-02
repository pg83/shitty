/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include "pty.h"
#include "session.h"
#include "startup.h"
#include "composer.h"

#include <lib/vterm/fatal.h>
#include <lib/vterm/vterm.h>
#include <lib/vterm/listener.h>

#include <std/tst/ut.h>
#include <std/ios/out.h>
#include <std/ios/input.h>
#include <std/ios/output.h>
#include <std/lib/buffer.h>
#include <std/lib/vector.h>
#include <std/mem/obj_pool.h>
#include <std/mem/small_obj_allocator.h>

#include <plt/fiber.h>
#include <plt/platform.h>
#include <plt/platform_headless.h>
#include <plt/poller_loop.h>

using namespace stl;

namespace {
    // A trivially owned chunk for the stub: header and payload in one
    // small-obj allocation, released on send.
    struct StubChunk final: public PtyHandle::Chunk, public stl::Newable {
        void* data() override {
            return this + 1;
        }

        size_t length() override {
            return used;
        }

        Chunk* next() override {
            return nullptr;
        }

        SmallObjAllocator* owner = nullptr;
        u32 allocated = 0;
        u32 used = 0;
    };

    struct StubHandle final: public PtyHandle {
        StubHandle(Composer& composer_, size_t* destroyed_, bool* writeEntered, bool* writeResumed)
            : composer(composer_)
            , destroyed(destroyed_)
            , entered(writeEntered)
            , resumed(writeResumed)
        {
        }

        ~StubHandle() noexcept {
            ++*destroyed;
        }

        void resize(const PtySize& requested) override {
            size = requested;
            ++resizes;
        }

        void engage() override {
        }

        Chunk* allocate(size_t len) override {
            constexpr size_t cap = smallObjMaxSize - sizeof(StubChunk);
            const size_t granted = len < cap ? len : cap;
            auto* const chunk = new (composer.smallObjects->allocate(sizeof(StubChunk) + granted)) StubChunk;
            chunk->owner = composer.smallObjects;
            chunk->allocated = (u32)(sizeof(StubChunk) + granted);
            chunk->used = (u32)(granted);
            return chunk;
        }

        void send(Chunk* chunk, size_t len) override {
            auto* const block = static_cast<StubChunk*>(chunk);
            if (log != nullptr) {
                log->append(block->data(), len);
            }
            if (entered != nullptr) {
                *entered = true;
                composer.scheduler->current()->park();
                *resumed = true;
            }
            block->owner->deallocate(block, block->allocated);
        }

        plt::Fiber* reader = nullptr;

        Chunk* acquire() override {
            reader = composer.scheduler->current();
            reader->park();
            return nullptr;
        }

        void release(Chunk*) override {
        }

        pid_t foregroundProcessGroup() override {
            return 0;
        }

        Composer& composer;
        size_t* destroyed;
        bool* entered;
        bool* resumed;
        Buffer* log = nullptr;
        PtySize size{};
        size_t resizes = 0;
    };

    struct StubPty final: public Pty {
        StubPty(Composer& composer_, size_t& destroyed_)
            : composer(composer_)
            , destroyed(destroyed_)
        {
        }

        PtyHandle* spawn(ObjPool& owner, const LaunchCommand&) override {
            StubHandle* const handle = owner.make<StubHandle>(composer, &destroyed, blockNextWrite ? &writeEntered : nullptr, blockNextWrite ? &writeResumed : nullptr);
            if (refuseSpawn) {
                raiseError(StringView(u8"test pty spawn refused"));
            }
            blockNextWrite = false;
            handles.pushBack(handle);
            return handle;
        }

        Composer& composer;
        Vector<StubHandle*> handles;
        size_t& destroyed;
        bool refuseSpawn = false;
        bool blockNextWrite = false;
        bool writeEntered = false;
        bool writeResumed = false;
    };

    void publish(IntrusiveList& listeners) {
        for (IntrusiveNode* node = listeners.mutFront(); node != listeners.mutEnd();) {
            Listener* const listener = static_cast<Listener*>(node);
            node = node->next;
            listener->onListen();
        }
    }

    struct Harness {
        explicit Harness(size_t* destroyed = nullptr, bool refuseInitialSpawn = false)
            : composer(*pool->make<Composer>(pool.mutPtr()))
            , pty(composer, destroyed == nullptr ? ownedDestroyed : *destroyed)
        {
            composer.platform = plt::createHeadlessPlatform(*composer.pool);
            composer.window = composer.platform->createWindow(*composer.pool, {.width = 80, .height = 24});
            composer.installVtHost();
            composer.geometry.setCellPixelSize(1, 1);
            composer.resizeWindow(80, 24);
            composer.pty = &pty;
            composer.launch = &command;
            pty.refuseSpawn = refuseInitialSpawn;
            sessions = SessionSet::create(composer);
        }

        void newTab() {
            publish(composer.newTabListeners);
        }

        void closeTab() {
            publish(composer.closeTabListeners);
        }

        void nextTab() {
            publish(composer.nextTabListeners);
        }

        void previousTab() {
            publish(composer.prevTabListeners);
        }

        void splitVertical() {
            publish(composer.splitVerticalListeners);
        }

        void splitHorizontal() {
            publish(composer.splitHorizontalListeners);
        }

        void closePane() {
            publish(composer.closePaneListeners);
        }

        void focusPaneLeft() {
            publish(composer.focusPaneLeftListeners);
        }

        void focusPaneRight() {
            publish(composer.focusPaneRightListeners);
        }

        void focusNextPane() {
            publish(composer.focusPaneNextListeners);
        }

        size_t ownedDestroyed = 0;
        ObjPool::Ref pool = ObjPool::fromMemory();
        Composer& composer;
        LaunchCommand command;
        StubPty pty;
        SessionSet* sessions = nullptr;
    };
}

namespace {
    struct ModelProbe final: public Listener {
        explicit ModelProbe(SessionSet* sessions_);

        void onListen(void*) override;

        SessionSet* sessions;
        size_t count = 0;
        size_t active = 0;
        unsigned notified = 0;
    };
}

ModelProbe::ModelProbe(SessionSet* sessions_)
    : sessions(sessions_)
{
}

void ModelProbe::onListen(void*) {
    count = sessions->count();
    active = sessions->activeIndex();
    ++notified;
}

STD_TEST_SUITE(SessionSet) {
    STD_TEST(TabModelCommitsBeforeItNotifies) {
        Harness harness;
        ModelProbe probe{harness.sessions};
        harness.composer.sessionsChangedListeners.pushBack(&probe);

        harness.newTab();
        STD_INSIST(probe.notified != 0);
        STD_INSIST(probe.count == 2);
        STD_INSIST(probe.active == 1);
        STD_INSIST(harness.sessions->title(0).length() == 0);

        harness.sessions->activate(0);
        STD_INSIST(probe.active == 0);

        harness.closeTab();
        STD_INSIST(probe.count == 1);
        STD_INSIST(probe.active == 0);
    }

    STD_TEST(DirectSelectionChordsPickTheirTab) {
        Harness harness;
        harness.newTab();
        harness.newTab();
        STD_INSIST(harness.sessions->activeIndex() == 2);

        publish(harness.composer.selectTabListeners[0]);
        STD_INSIST(harness.sessions->activeIndex() == 0);

        // The ninth chord means "the last tab" however many there are.
        publish(harness.composer.selectTabListeners[8]);
        STD_INSIST(harness.sessions->activeIndex() == 2);

        // Out-of-range and already-active chords change nothing.
        publish(harness.composer.selectTabListeners[6]);
        STD_INSIST(harness.sessions->activeIndex() == 2);
        publish(harness.composer.selectTabListeners[2]);
        STD_INSIST(harness.sessions->activeIndex() == 2);
    }

    STD_TEST(ClosingABackgroundTabKeepsTheViewPut) {
        Harness harness;
        ModelProbe probe{harness.sessions};
        harness.composer.sessionsChangedListeners.pushBack(&probe);

        harness.newTab();
        harness.newTab();
        STD_INSIST(harness.sessions->activeIndex() == 2);
        Vterm* const watched = harness.sessions->activeTerminal();

        STD_INSIST(harness.sessions->close(0));
        STD_INSIST(harness.sessions->activeTerminal() == watched);
        STD_INSIST(probe.count == 2);
        STD_INSIST(probe.active == 1);

        STD_INSIST(harness.sessions->close(0));
        STD_INSIST(harness.sessions->activeTerminal() == watched);
        STD_INSIST(probe.count == 1);
        STD_INSIST(probe.active == 0);
    }

    STD_TEST(BackgroundPaneExitRefreshesTheInactiveTabTitle) {
        Harness harness;
        harness.sessions->activeTerminal()->feedPty(StringView(u8"\x1b]2;survivor\x07"));
        harness.splitVertical();
        harness.sessions->activeTerminal()->feedPty(StringView(u8"\x1b]2;temporary\x07"));
        harness.newTab();
        Vterm* const active = harness.sessions->activeTerminal();
        STD_INSIST(harness.sessions->title(0) == StringView(u8"temporary"));

        // Let the pending reader report EOF, then deliver its loop wake.
        harness.pty.handles[1]->reader->wake();
        auto* poller = static_cast<plt::PollerLoop*>(harness.composer.platform->poller());
        poller->dispatchTimers();
        poller->wait(0);

        STD_INSIST(harness.sessions->activeTerminal() == active);
        STD_INSIST(harness.sessions->title(0) == StringView(u8"survivor"));
    }

    STD_TEST(CreateOpensAndActivatesTheFirstSession) {
        Harness harness;

        STD_INSIST(SessionSet::liveSessions == 1);
        STD_INSIST(harness.pty.handles.length() == 1);
        STD_INSIST(harness.sessions->activeTerminal() != nullptr);
        STD_INSIST(harness.pty.handles[0]->resizes == 1);
    }

    STD_TEST(NewTabUsesTheSameProductionSpawnPath) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();

        harness.newTab();

        STD_INSIST(SessionSet::liveSessions == 2);
        STD_INSIST(harness.pty.handles.length() == 2);
        STD_INSIST(harness.sessions->activeTerminal() != first);
    }

    STD_TEST(RefusedNewTabPreservesExistingSessionsAndCanRetry) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        first->feedPty(StringView(u8"\x1b]2;first\x07"));
        harness.newTab();
        Vterm* const second = harness.sessions->activeTerminal();
        second->feedPty(StringView(u8"\x1b]2;second\x07"));
        ModelProbe probe{harness.sessions};
        harness.composer.sessionsChangedListeners.pushBack(&probe);
        harness.pty.refuseSpawn = true;

        for (size_t attempt = 0; attempt < 3; ++attempt) {
            harness.newTab();
            STD_INSIST(harness.sessions->count() == 2);
            STD_INSIST(SessionSet::liveSessions == 2);
            STD_INSIST(harness.sessions->activeIndex() == 1);
            STD_INSIST(harness.sessions->activeTerminal() == second);
            STD_INSIST(harness.sessions->title(0) == StringView(u8"first"));
            STD_INSIST(harness.sessions->title(1) == StringView(u8"second"));
            STD_INSIST(harness.pty.handles.length() == 2);
            STD_INSIST(harness.pty.destroyed == attempt + 1);
            STD_INSIST(probe.notified == 0);
        }

        Buffer firstInput;
        Buffer secondInput;
        harness.pty.handles[0]->log = &firstInput;
        harness.pty.handles[1]->log = &secondInput;
        publish(harness.composer.clearListeners);
        harness.previousTab();
        STD_INSIST(harness.sessions->activeTerminal() == first);
        publish(harness.composer.clearListeners);
        STD_INSIST(StringView(firstInput) == StringView(u8"\x0c"));
        STD_INSIST(StringView(secondInput) == StringView(u8"\x0c"));

        harness.pty.refuseSpawn = false;
        harness.newTab();
        STD_INSIST(harness.sessions->count() == 3);
        STD_INSIST(SessionSet::liveSessions == 3);
        STD_INSIST(harness.sessions->activeIndex() == 2);
        STD_INSIST(harness.sessions->activeTerminal() != first);
        STD_INSIST(harness.sessions->activeTerminal() != second);
        STD_INSIST(harness.pty.handles.length() == 3);
        STD_INSIST(probe.count == 3);
        STD_INSIST(probe.active == 2);
        STD_INSIST(harness.pty.destroyed == 3);
    }

    STD_TEST(RefusedInitialSpawnPropagatesAndReleasesItsArena) {
        size_t destroyed = 0;
        bool refused = false;
        try {
            Harness harness(&destroyed, true);
        } catch (FatalError& error) {
            STD_INSIST(error.description() == StringView(u8"test pty spawn refused"));
            refused = true;
        }
        STD_INSIST(refused);
        STD_INSIST(destroyed == 1);
        STD_INSIST(SessionSet::liveSessions == 0);
    }

    STD_TEST(NextAndPreviousWrapAround) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        harness.newTab();
        Vterm* const second = harness.sessions->activeTerminal();
        harness.newTab();
        Vterm* const third = harness.sessions->activeTerminal();

        harness.nextTab();
        STD_INSIST(harness.sessions->activeTerminal() == first);
        harness.nextTab();
        STD_INSIST(harness.sessions->activeTerminal() == second);
        harness.previousTab();
        STD_INSIST(harness.sessions->activeTerminal() == first);
        harness.previousTab();
        STD_INSIST(harness.sessions->activeTerminal() == third);
    }

    STD_TEST(SwitchingOneSessionStaysPut) {
        Harness harness;
        Vterm* const only = harness.sessions->activeTerminal();

        harness.nextTab();
        harness.previousTab();

        STD_INSIST(harness.sessions->activeTerminal() == only);
    }

    STD_TEST(CloseTabDestroysItsWholeArena) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        harness.newTab();

        harness.closeTab();

        STD_INSIST(SessionSet::liveSessions == 1);
        STD_INSIST(harness.pty.destroyed == 1);
        STD_INSIST(harness.sessions->activeTerminal() == first);
    }

    STD_TEST(ClosingSplitTabsPreservesShiftedTabStorage) {
        Harness harness;
        harness.splitVertical();
        harness.newTab();
        Vterm* const survivor = harness.sessions->activeTerminal();
        STD_INSIST(harness.sessions->renameTab(1, StringView(u8"keep")));
        STD_INSIST(harness.sessions->close(0));
        STD_INSIST(harness.sessions->activeTerminal() == survivor);
        STD_INSIST(harness.sessions->title(0) == StringView(u8"keep"));
        harness.newTab();
        harness.closeTab();
        STD_INSIST(harness.sessions->activeTerminal() == survivor);
        harness.closeTab();
        STD_INSIST(harness.sessions->activeTerminal() == survivor);
    }

    STD_TEST(ClosingTheLastSessionReportsNoLiveSessions) {
        Harness harness;

        harness.closeTab();

        STD_INSIST(SessionSet::liveSessions == 0);
    }

    STD_TEST(TeardownReleasesEverySessionArena) {
        size_t destroyed = 0;
        {
            Harness harness(&destroyed);
            harness.newTab();
        }

        STD_INSIST(destroyed == 2);

        STD_INSIST(SessionSet::liveSessions == 0);
    }

    STD_TEST(ResizeReachesEverySessionHandle) {
        Harness harness;
        harness.newTab();
        const size_t firstResizes = harness.pty.handles[0]->resizes;
        const size_t secondResizes = harness.pty.handles[1]->resizes;

        harness.composer.resizeWindow(100, 40);

        STD_INSIST(harness.pty.handles[0]->resizes == firstResizes + 1);
        STD_INSIST(harness.pty.handles[1]->resizes == secondResizes + 1);
    }

    STD_TEST(ClosingReleasesAParkedClientWriteFiber) {
        Harness harness;
        harness.pty.blockNextWrite = true;
        harness.newTab();

        harness.sessions->activeTerminal()->sendBytes(StringView(u8"x"), true);
        STD_INSIST(harness.pty.writeEntered);
        STD_INSIST(!harness.pty.writeResumed);

        harness.closeTab();

        STD_INSIST(harness.pty.destroyed == 1);
        STD_INSIST(!harness.pty.writeResumed);
    }

    // The natural-editing chords translate to their readline escapes on
    // the active session's PTY, in publish order.
    STD_TEST(ReadlineChordsReachThePty) {
        Harness harness;
        Buffer sent;
        harness.pty.handles[0]->log = &sent;

        publish(harness.composer.wordLeftListeners);
        publish(harness.composer.wordRightListeners);
        publish(harness.composer.lineStartListeners);
        publish(harness.composer.lineEndListeners);
        publish(harness.composer.killLineListeners);
        publish(harness.composer.eraseWordListeners);

        STD_INSIST(StringView(sent) == StringView(u8"\033b\033f\x01\x05\x15\x1b\x7f"));
    }

    STD_TEST(SessionCountDoesNotLengthenTheInputChain) {
        Harness harness;
        harness.newTab();
        harness.newTab();
        size_t handlers = 0;
        for (IntrusiveNode* node = harness.composer.inputHandlers.mutFront(); node != harness.composer.inputHandlers.mutEnd(); node = node->next) {
            ++handlers;
        }

        // InputBindings and the one SessionSet handler.
        STD_INSIST(handlers == 2);
    }

    STD_TEST(SplitVerticalDividesTheTabAndFocusesTheNewPane) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();

        harness.splitVertical();

        STD_INSIST(harness.sessions->count() == 1);
        STD_INSIST(harness.sessions->visiblePaneCount() == 2);
        STD_INSIST(SessionSet::liveSessions == 2);
        STD_INSIST(harness.pty.handles.length() == 2);
        STD_INSIST(harness.sessions->activeTerminal() != first);
        VisiblePane left;
        VisiblePane right;
        STD_INSIST(harness.sessions->visiblePane(0, left));
        STD_INSIST(harness.sessions->visiblePane(1, right));
        STD_INSIST(left.terminal == first && !left.focused);
        STD_INSIST(left.cellX == 0 && left.columns == 39 && left.rows == 24);
        STD_INSIST(right.focused && right.cellX == 40 && right.columns == 40 && right.rows == 24);
        // Both panes' ptys track their own geometry.
        STD_INSIST(harness.pty.handles[0]->size.columns == 39);
        STD_INSIST(harness.pty.handles[1]->size.columns == 40);
        STD_INSIST(harness.pty.handles[1]->resizes >= 1);
    }

    STD_TEST(SplitHorizontalStacksThePanes) {
        Harness harness;

        harness.splitHorizontal();

        STD_INSIST(harness.sessions->visiblePaneCount() == 2);
        VisiblePane top;
        VisiblePane bottom;
        STD_INSIST(harness.sessions->visiblePane(0, top));
        STD_INSIST(harness.sessions->visiblePane(1, bottom));
        STD_INSIST(top.cellY == 0 && top.rows == 11 && top.columns == 80);
        STD_INSIST(bottom.cellY == 12 && bottom.rows == 12 && bottom.focused);
        STD_INSIST(harness.pty.handles[0]->size.rows == 11);
        STD_INSIST(harness.pty.handles[1]->size.rows == 12);
    }

    STD_TEST(RefusedSplitSpawnKeepsTheSinglePane) {
        Harness harness;
        Vterm* const only = harness.sessions->activeTerminal();
        harness.pty.refuseSpawn = true;

        harness.splitVertical();

        STD_INSIST(harness.sessions->visiblePaneCount() == 1);
        STD_INSIST(harness.sessions->activeTerminal() == only);
        STD_INSIST(SessionSet::liveSessions == 1);

        harness.pty.refuseSpawn = false;
        harness.splitVertical();
        STD_INSIST(harness.sessions->visiblePaneCount() == 2);
    }

    STD_TEST(SplitRefusesAPaneTooSmallToDivide) {
        Harness harness;
        harness.composer.resizeWindow(4, 24);

        harness.splitVertical();

        STD_INSIST(harness.sessions->visiblePaneCount() == 1);
    }

    STD_TEST(OneColumnResizeSuppliesEveryRowOfBothPanes) {
        Harness harness;
        harness.splitVertical();
        VisiblePane pane;
        for (size_t at = 0; at < 2; ++at) {
            STD_INSIST(harness.sessions->visiblePane(at, pane));
            STD_INSIST(pane.terminal->output() != nullptr);
            pane.terminal->consume();
        }
        harness.composer.resizeWindow(81, 24);
        for (size_t at = 0; at < 2; ++at) {
            STD_INSIST(harness.sessions->visiblePane(at, pane));
            STD_INSIST(pane.columns == 40);
            const TerminalUpdate* update = pane.terminal->output();
            STD_INSIST(update != nullptr && update->rowCount == pane.rows);
            for (size_t row = 0; row < pane.rows; ++row) {
                STD_INSIST(update->rows[row].row == row && update->rows[row].cells != nullptr);
            }
        }
    }

    STD_TEST(CollapsedPanesCannotReceiveFocus) {
        Harness harness;
        harness.splitVertical();
        Vterm* const right = harness.sessions->activeTerminal();
        harness.focusPaneLeft();
        STD_INSIST(harness.sessions->activeTerminal() != right);
        harness.composer.resizeWindow(2, 24);
        STD_INSIST(harness.sessions->activeTerminal() == right);
        harness.focusPaneLeft();
        STD_INSIST(!harness.sessions->focusNextPane());
        STD_INSIST(!harness.sessions->focusPreviousPane());
        STD_INSIST(harness.sessions->activeTerminal() == right);
        harness.composer.resizeWindow(1, 24);
        VisiblePane pane;
        STD_INSIST(harness.sessions->visiblePane(0, pane));
        STD_INSIST(pane.focused && pane.cellX == 0 && pane.columns == 1);
        harness.composer.resizeWindow(80, 24);
        STD_INSIST(harness.sessions->focusPreviousPane());
        STD_INSIST(harness.sessions->activeTerminal() != right);
    }

    STD_TEST(ClosingAPaneExpandsItsSibling) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        harness.splitVertical();
        Vterm* const second = harness.sessions->activeTerminal();
        STD_INSIST(second != first);

        harness.closePane();

        STD_INSIST(harness.sessions->visiblePaneCount() == 1);
        STD_INSIST(harness.sessions->activeTerminal() == first);
        STD_INSIST(SessionSet::liveSessions == 1);
        VisiblePane only;
        STD_INSIST(harness.sessions->visiblePane(0, only));
        STD_INSIST(only.focused && only.columns == 80 && only.rows == 24);
        STD_INSIST(harness.pty.handles[0]->size.columns == 80);
    }

    STD_TEST(CloseTabClosesTheFocusedPaneBeforeTheTab) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        harness.splitVertical();

        harness.closeTab();

        STD_INSIST(harness.sessions->visiblePaneCount() == 1);
        STD_INSIST(harness.sessions->count() == 1);
        STD_INSIST(harness.sessions->activeTerminal() == first);
    }

    STD_TEST(NestedSplitCloseKeepsFocusAndGeometry) {
        Harness harness;
        harness.splitVertical();
        harness.splitHorizontal();
        STD_INSIST(harness.sessions->visiblePaneCount() == 3);

        harness.closePane();

        STD_INSIST(harness.sessions->visiblePaneCount() == 2);
        VisiblePane right;
        STD_INSIST(harness.sessions->visiblePane(1, right));
        // The surviving right pane takes the full height and the focus
        // the closed pane held.
        STD_INSIST(right.focused && right.rows == 24 && right.cellY == 0);
        STD_INSIST(harness.sessions->activeTerminal() == right.terminal);
    }

    STD_TEST(ClosingTwoPanesInOneSubtreeCollapsesCleanly) {
        Harness harness;
        harness.splitVertical();
        harness.splitHorizontal();
        harness.splitHorizontal();
        STD_INSIST(harness.sessions->visiblePaneCount() == 4);

        harness.closePane();
        harness.closePane();

        STD_INSIST(harness.sessions->visiblePaneCount() == 2);
        VisiblePane right;
        STD_INSIST(harness.sessions->visiblePane(1, right));
        // The surviving right pane owns the full height again: repeated
        // closes in one subtree must collapse through the live tree,
        // not through slots orphaned by the first close.
        STD_INSIST(right.cellY == 0 && right.rows == 24 && right.cellX == 40 && right.columns == 40);
        STD_INSIST(SessionSet::liveSessions == 2);
    }

    STD_TEST(SplitAfterClosingAPaneKeepsTheNewPaneVisible) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        harness.splitVertical();
        // Close the focused (second) pane: the first survives, and its
        // old slot stays behind in the layout tree as an orphan that
        // still carries its id.
        harness.closePane();
        STD_INSIST(harness.sessions->visiblePaneCount() == 1);
        STD_INSIST(harness.sessions->activeTerminal() == first);

        // Split the survivor, then cycle back to it and split again. The
        // second split must grow the live tree; a lookup that matched the
        // orphan instead reports success and spawns a pane no rectangle
        // covers, so the third pane never presents.
        harness.splitHorizontal();
        STD_INSIST(harness.sessions->visiblePaneCount() == 2);
        harness.focusNextPane();
        STD_INSIST(harness.sessions->activeTerminal() == first);
        harness.splitHorizontal();
        STD_INSIST(harness.sessions->visiblePaneCount() == 3);
        u64 rowsTotal = 0;
        u64 columnsTotal = 0;
        VisiblePane pane;
        for (size_t at = 0; at < 3; ++at) {
            STD_INSIST(harness.sessions->visiblePane(at, pane));
            STD_INSIST(pane.rows != 0 && pane.columns != 0);
            rowsTotal += pane.rows;
            columnsTotal += pane.columns;
        }
        // Three stacked panes span the full width and fill the height
        // apart from the two one-cell separator rows.
        STD_INSIST(rowsTotal == 22 && columnsTotal == 240);
        STD_INSIST(SessionSet::liveSessions == 3);
    }

    STD_TEST(DirectionalAndCyclicPaneFocus) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        harness.splitVertical();
        Vterm* const second = harness.sessions->activeTerminal();

        harness.focusPaneLeft();
        STD_INSIST(harness.sessions->activeTerminal() == first);
        harness.focusPaneRight();
        STD_INSIST(harness.sessions->activeTerminal() == second);
        harness.focusNextPane();
        STD_INSIST(harness.sessions->activeTerminal() == first);
    }

    struct CountContextMenu final: public Listener {
        void onListen(void* argument) override {
            ++calls;
            static_cast<ContextMenuRequest*>(argument)->handled = true;
        }

        size_t calls = 0;
    };

    STD_TEST(RightClickOffersAMenuOnlyWithoutMouseTracking) {
        Harness harness;
        CountContextMenu menu;
        harness.composer.contextMenuListeners.pushBack(&menu);
        const plt::PointerButtonInput press{.button = plt::PointerButton::Secondary, .pressed = true, .pixelX = 10, .pixelY = 5};
        const plt::PointerButtonInput release{.button = plt::PointerButton::Secondary, .pressed = false, .pixelX = 10, .pixelY = 5};

        harness.composer.input->pointerButton(press);
        STD_INSIST(menu.calls == 1);
        harness.composer.input->pointerButton(release);
        STD_INSIST(menu.calls == 1);

        // Shift+right-click keeps its terminal meaning (the selection
        // gesture), menu or not.
        harness.composer.input->pointerButton({.button = plt::PointerButton::Secondary, .pressed = true, .pixelX = 10, .pixelY = 5, .modifiers = plt::InputShift});
        STD_INSIST(menu.calls == 1);
        harness.composer.input->pointerButton(release);

        // An application that enabled mouse reporting owns the click.
        harness.sessions->activeTerminal()->feedPty(StringView(u8"\x1b[?1000h"));
        harness.composer.input->pointerButton(press);
        STD_INSIST(menu.calls == 1);
        harness.composer.input->pointerButton(release);
    }

    STD_TEST(ExtremeShrinkHidesZeroSizePanesWithoutBreaking) {
        Harness harness;
        harness.splitVertical();
        STD_INSIST(harness.sessions->visiblePaneCount() == 2);

        // Two cells of window cannot hold two panes plus a separator:
        // one pane's rectangle collapses to zero. It leaves the
        // visible set (its terminal keeps its clamped grid) instead of
        // presenting a mismatched update forever.
        harness.composer.resizeWindow(2, 24);
        STD_INSIST(harness.sessions->visiblePaneCount() == 1);
        STD_INSIST(harness.sessions->activeTerminal() != nullptr);

        harness.composer.resizeWindow(80, 24);
        STD_INSIST(harness.sessions->visiblePaneCount() == 2);
    }

    STD_TEST(RenameTabOverridesAndClears) {
        Harness harness;
        harness.newTab();
        harness.sessions->activeTerminal()->feedPty(StringView(u8"\x1b]2;pane title\x07"));
        STD_INSIST(harness.sessions->title(1) == StringView(u8"pane title"));

        STD_INSIST(harness.sessions->renameTab(1, StringView(u8"build")));
        STD_INSIST(harness.sessions->title(1) == StringView(u8"build"));
        // A fresh pane title does not displace the manual name.
        harness.sessions->activeTerminal()->feedPty(StringView(u8"\x1b]2;other\x07"));
        STD_INSIST(harness.sessions->title(1) == StringView(u8"build"));

        STD_INSIST(harness.sessions->renameTab(1, StringView{}));
        STD_INSIST(harness.sessions->title(1) == StringView(u8"other"));
        STD_INSIST(!harness.sessions->renameTab(9, StringView(u8"nope")));
    }

    STD_TEST(PrepareContextMenuFocusesAndGatesOnMouseTracking) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        harness.splitVertical();
        Vterm* const second = harness.sessions->activeTerminal();
        int visible = -1;

        STD_INSIST(harness.sessions->prepareContextMenu(60, 5, visible));
        STD_INSIST(visible == 1);
        STD_INSIST(harness.sessions->activeTerminal() == second);

        STD_INSIST(harness.sessions->prepareContextMenu(10, 5, visible));
        STD_INSIST(visible == 0);
        STD_INSIST(harness.sessions->activeTerminal() == first);

        // An application that enabled mouse reporting owns the click:
        // no menu is offered (the real event then flows to it).
        first->feedPty(StringView(u8"\x1b[?1000h"));
        STD_INSIST(!harness.sessions->prepareContextMenu(10, 5, visible));
    }

    STD_TEST(ShiftRightClickFocusesThePaneUnderThePointer) {
        // Shift+right-click is the selection gesture, and selection is
        // per-pane: the gesture must reach the terminal under the pointer,
        // which means the press focuses that pane exactly like a plain
        // click does. What must not happen is the menu walk moving focus a
        // second time, or on a refusal.
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        harness.splitVertical();
        Vterm* const second = harness.sessions->activeTerminal();
        STD_INSIST(harness.sessions->activeTerminal() == second);

        CountContextMenu menu;
        harness.composer.contextMenuListeners.pushBack(&menu);
        // Shift held: the press belongs to the selection, so no menu is
        // offered - but the left pane takes focus so the selection lands
        // in the pane the user pointed at.
        harness.composer.input->pointerButton({.button = plt::PointerButton::Secondary, .pressed = true, .pixelX = 10, .pixelY = 5, .modifiers = plt::InputShift});
        STD_INSIST(menu.calls == 0);
        STD_INSIST(harness.sessions->activeTerminal() == first);
        harness.composer.input->pointerButton({.button = plt::PointerButton::Secondary, .pressed = false, .pixelX = 10, .pixelY = 5, .modifiers = plt::InputShift});
    }

    STD_TEST(ARefusedContextMenuLeavesFocusAlone) {
        // An application that took the mouse keeps the click. Refusing the
        // menu must not re-target the tab as a side effect.
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        harness.splitVertical();
        Vterm* const second = harness.sessions->activeTerminal();
        int visible = -1;
        STD_INSIST(harness.sessions->activeTerminal() == second);

        first->feedPty(StringView(u8"\x1b[?1000h"));
        STD_INSIST(!harness.sessions->prepareContextMenu(10, 5, visible));
        STD_INSIST(harness.sessions->activeTerminal() == second);
    }

    STD_TEST(CollapsedPanePtyMatchesItsClampedGrid) {
        // A pane collapsed to zero cells keeps a one-cell grid
        // (VtGeometry::resizeCells floors at one), so its child must be told
        // that clamped size. The old code reported the window-wide grid
        // instead, so a full-screen application in a collapsed pane sized
        // itself to a terminal it never rendered into.
        Harness harness;
        harness.splitHorizontal();
        // Two rows cannot hold two panes plus a divider: the split gives the
        // top pane zero rows and the bottom one a single row.
        harness.composer.resizeWindow(80, 2);
        STD_INSIST(harness.sessions->visiblePaneCount() == 1);

        // Handles follow pane order: the first pane is the top one.
        StubHandle* const top = harness.pty.handles[0];
        StubHandle* const bottom = harness.pty.handles[1];
        // The collapsed pane hears one row - not the window's two, which is
        // what the window grid would have said.
        STD_INSIST(top->size.rows == 1);
        STD_INSIST(top->size.columns == 80);
        // The visible pane spans the window that is left.
        STD_INSIST(bottom->size.rows == 1);
        STD_INSIST(bottom->size.columns == 80);

        // Re-expanding restores real dimensions, so a child is never left
        // pinned at the collapsed size.
        harness.composer.resizeWindow(80, 24);
        STD_INSIST(top->size.rows > 1);
        STD_INSIST(harness.sessions->visiblePaneCount() == 2);
    }

    STD_TEST(PrepareContextMenuMapsStackedPanesFromTheTopLeft) {
        // Pixels arrive with the origin at the window's top-left corner,
        // so in a horizontal (stacked) split a small y is the top pane.
        // A caller that hands over AppKit's bottom-up view point instead
        // focuses the mirrored pane, which looks harmless in a side-by-
        // side split and wrong as soon as the panes stack.
        Harness harness;
        Vterm* const top = harness.sessions->activeTerminal();
        harness.splitHorizontal();
        Vterm* const bottom = harness.sessions->activeTerminal();
        int visible = -1;

        STD_INSIST(harness.sessions->prepareContextMenu(5, 20, visible));
        STD_INSIST(visible == 1);
        STD_INSIST(harness.sessions->activeTerminal() == bottom);

        STD_INSIST(harness.sessions->prepareContextMenu(5, 2, visible));
        STD_INSIST(visible == 0);
        STD_INSIST(harness.sessions->activeTerminal() == top);
    }

    STD_TEST(PointerPressInASiblingPaneFocusesIt) {
        Harness harness;
        Vterm* const first = harness.sessions->activeTerminal();
        harness.splitVertical();
        STD_INSIST(harness.sessions->activeTerminal() != first);

        harness.composer.input->pointerButton({.button = plt::PointerButton::Primary, .pressed = true, .pixelX = 10, .pixelY = 5});
        STD_INSIST(harness.sessions->activeTerminal() == first);
        harness.composer.input->pointerButton({.button = plt::PointerButton::Primary, .pressed = false, .pixelX = 10, .pixelY = 5});
    }
}
