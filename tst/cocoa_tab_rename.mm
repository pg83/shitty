/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include <lib/shitty/options.h>
#include <lib/shitty/terminal_colors.h>
#include <lib/shitty/configuration.h>
#include <lib/shitty/session.h>
#include <lib/vterm/listener.h>
#include <lib/shitty/composer.h>
#include <lib/shitty/window_ui.h>

#include <std/lib/buffer.h>
#include <std/mem/obj_pool.h>

#include <plt/window.h>
#include <plt/platform_cocoa.h>
#include <plt/platform.h>

#define Point MacLegacyPoint
#define Rect MacLegacyRect
#import <AppKit/AppKit.h>
#undef Rect
#undef Point

#import <objc/runtime.h>

#include <assert.h>
#include <stdio.h>

using namespace stl;

namespace {
    struct TestSessions final: SessionSet {
        Vterm* activeTerminal() const override {
            return nullptr;
        }

        size_t panes = 0;
        size_t focus = 0;
        size_t visiblePaneCount() const override {
            return panes;
        }

        bool visiblePane(size_t index, VisiblePane& pane) const override {
            pane.cellX = index * 11;
            pane.columns = 10;
            pane.rows = 5;
            pane.focused = index == focus;
            return index < panes;
        }

        size_t count() const override {
            return tabCount;
        }

        u64 firstId = 1;
        u64 tabId(size_t index) const override {
            return index < tabCount ? firstId + index : 0;
        }

        size_t activeIndex() const override {
            return active;
        }

        StringView title(size_t index) const override {
            return index == 0 ? StringView(u8"First title") : StringView(u8"Second title");
        }

        void activate(size_t index) override {
            active = index;
        }

        bool renameTab(size_t index, StringView title) override {
            renamed = index;
            name = Buffer(title);
            return true;
        }

        void newSession() override {
        }

        bool closed = false;
        bool close(size_t) override {
            closed = true;
            return true;
        }

        bool prepareContextMenu(int, int, int&) override {
            return false;
        }

        bool splitVertical() override {
            return false;
        }

        bool splitHorizontal() override {
            return false;
        }

        bool closeFocusedPane() override {
            return false;
        }

        bool focusNextPane() override {
            return false;
        }

        bool focusPreviousPane() override {
            return false;
        }

        bool focusPane(PaneDirection) override {
            return false;
        }

        size_t tabCount = 2;
        size_t active = 0;
        size_t renamed = (size_t)(-1);
        Buffer name;
    };

    static NSView* findView(NSView* parent, Class type) {
        if ([parent isKindOfClass:type]) {
            return parent;
        }
        for (NSView* child in parent.subviews) {
            if (NSView* match = findView(child, type)) {
                return match;
            }
        }
        return nil;
    }

    static void drainMainQueue() {
        __block BOOL done = NO;
        dispatch_async(dispatch_get_main_queue(), ^{
          done = YES;
        });
        NSDate* const deadline = [NSDate dateWithTimeIntervalSinceNow:2];
        while (!done && deadline.timeIntervalSinceNow > 0) {
            [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.001]];
        }
        assert(done);
    }

    static void publishTabs(Composer& composer) {
        for (IntrusiveNode* node = composer.sessionsChangedListeners.mutFront(); node != composer.sessionsChangedListeners.mutEnd(); node = node->next) {
            static_cast<Listener*>(node)->onListen();
        }
        drainMainQueue();
    }

    static NSMenu* capturedMenu = nil;

    static void captureContextMenu(id, SEL, NSMenu* menu, NSEvent*, NSView*) {
        capturedMenu = [menu retain];
    }

    static NSMenuItem* renameItem(NSMenu* menu) {
        NSMenuItem* const item = [menu itemWithTitle:@"Rename Tab\u2026"];
        assert(item != nil);
        return item;
    }

    static void activate(NSMenuItem* item) {
        assert([NSApp sendAction:item.action to:item.target from:item]);
        drainMainQueue();
    }

    static NSTextView* fieldEditor(NSWindow* window, const char* stage) {
        NSResponder* const responder = window.firstResponder;
        if (![responder isKindOfClass:[NSTextView class]]) {
            fprintf(stderr, "%s: expected the tab field editor, got %s (content %s, layout %s)\n", stage, NSStringFromClass(responder.class).UTF8String, NSStringFromRect(window.contentView.bounds).UTF8String, NSStringFromRect(window.contentLayoutRect).UTF8String);
            abort();
        }
        NSTextView* const editor = (NSTextView*)(responder);
        assert(editor.isFieldEditor);
        return editor;
    }
}

int main() {
    @autoreleasepool {
        ObjPool::Ref pool = ObjPool::fromMemory();
        Composer& composer = *pool->make<Composer>(pool.mutPtr());
        Options* const options = pool->make<Options>();
        [NSApplication sharedApplication];
        NSApp.mainMenu = plt::cocoaBuildMainMenu(@"Pretty");
        NSString* configPath = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        options->configPath = pool->intern(StringView(configPath.UTF8String));
        options->tabPosition = TabPosition::Left;
        composer.setOptions(options);
        TestSessions sessions;
        composer.sessions = &sessions;
        composer.platform = plt::Platform::create(*pool);
        composer.window = composer.platform->createWindow(*pool, {.width = 640, .height = 400});
        NSWindow* const window = (__bridge NSWindow*)(composer.window->renderContext().window);
        NSView* const content = window.contentView;
        [window makeKeyWindow];
        assert([window makeFirstResponder:content]);
        createWindowUi(*pool, composer);
        // Move the strip live and click the first tab on every edge.
        const TabPosition positions[] = {TabPosition::Top, TabPosition::Bottom, TabPosition::Right, TabPosition::Left};
        for (TabPosition edge : positions) {
            options->tabPosition = edge;
            sessions.active = 1;
            publishTabs(composer);
            bool top = edge == TabPosition::Top;
            NSView* view = findView(content.superview, NSClassFromString(top ? @"CsdTabBarView" : @"TabStripView"));
            assert(view && !view.hidden && NSWidth(view.bounds) > 0 && NSHeight(view.bounds) > 0);
            bool vertical = edge == TabPosition::Left || edge == TabPosition::Right;
            NSPoint p = [view convertPoint:NSMakePoint(55, vertical ? 14 : NSMidY(view.bounds)) toView:nil];
            [view mouseDown:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:p modifierFlags:0 timestamp:0 windowNumber:window.windowNumber context:nil eventNumber:1 clickCount:1 pressure:1]];
            assert(sessions.active == 0 && !sessions.closed);
        }
        publishTabs(composer);
        NSArray* titles = @[@"File", @"Edit", @"View", @"Tab", @"Pane", @"Window"];
        for (NSUInteger i = 0; i < titles.count; ++i) {
            assert([[NSApp.mainMenu itemAtIndex:i + 1].title isEqual:titles[i]]);
        }
        NSMenu* tabMenu = [NSApp.mainMenu itemWithTitle:@"Tab"].submenu;
        assert(![tabMenu itemWithTitle:@"Settings…"] && ![tabMenu itemWithTitle:@"Split Down"]);
        assert([[NSApp.mainMenu itemWithTitle:@"Pane"].submenu itemWithTitle:@"Split Down"]);
        assert([[NSApp.mainMenu itemWithTitle:@"File"].submenu itemWithTitle:@"New Tab"]);
        assert(composer.tabStripThickness > 0);
        NSView* const strip = content.subviews.lastObject;
        assert(strip != nil);

        // Capture the real right-click menu without a modal tracking loop.
        Method const popup = class_getClassMethod(NSMenu.class, @selector(popUpContextMenu:withEvent:forView:));
        IMP const original = method_setImplementation(popup, (IMP)(captureContextMenu));
        const NSPoint point = [strip convertPoint:NSMakePoint(40, 42) toView:nil];
        NSEvent* const click = [NSEvent mouseEventWithType:NSEventTypeRightMouseDown location:point modifierFlags:0 timestamp:0 windowNumber:window.windowNumber context:nil eventNumber:1 clickCount:1 pressure:1];
        [strip rightMouseDown:click];
        method_setImplementation(popup, original);
        assert(capturedMenu != nil);

        NSMenuItem* const appRename = renameItem([NSApp.mainMenu itemWithTitle:@"Tab"].submenu);
        activate(appRename);
        NSTextView* editor = fieldEditor(window, "app menu after opening a context menu");
        assert([editor.string isEqualToString:@"First title"]);
        assert(NSEqualRanges(editor.selectedRange, NSMakeRange(0, editor.string.length)));
        [editor insertText:@"Discarded" replacementRange:NSMakeRange(NSNotFound, 0)];
        [editor doCommandBySelector:@selector(cancelOperation:)];
        assert(window.firstResponder == content);
        assert(strip.subviews.count == 0);
        assert(sessions.renamed == (size_t)(-1));

        activate(renameItem(capturedMenu));
        editor = fieldEditor(window, "context menu");
        assert(sessions.active == 1);
        assert([editor.string isEqualToString:@"Second title"]);

        // An earlier shell exits while the rename editor is open.
        sessions.firstId = 2;
        sessions.active = 0;
        publishTabs(composer);
        [editor doCommandBySelector:@selector(insertNewline:)];
        assert(sessions.renamed == 0);
        sessions.renamed = (size_t)(-1);
        sessions.firstId = 1;
        publishTabs(composer);
        activate(renameItem(capturedMenu));
        editor = fieldEditor(window, "before removing strip");

        // Removing the strip cancels its editor. The app command can
        // then open and commit a new editor for the only remaining tab.
        sessions.active = 0;
        sessions.tabCount = 1;
        publishTabs(composer);
        assert(composer.tabStripThickness == 0);
        assert(window.firstResponder == content);
        assert(sessions.renamed == (size_t)(-1));
        activate(appRename);
        editor = fieldEditor(window, "single-tab app menu");
        assert([editor.string isEqualToString:@"First title"]);
        assert(NSEqualRanges(editor.selectedRange, NSMakeRange(0, editor.string.length)));
        [editor insertText:@"Renamed" replacementRange:NSMakeRange(NSNotFound, 0)];
        [editor doCommandBySelector:@selector(insertNewline:)];
        assert(sessions.renamed == 0);
        assert(StringView(sessions.name) == StringView(u8"Renamed"));
        assert(window.firstResponder == content);
        assert(content.subviews.count == 0);
        [capturedMenu release];
        NSApp.mainMenu = nil;
        puts("Cocoa tab rename regressions passed");
    }
}
