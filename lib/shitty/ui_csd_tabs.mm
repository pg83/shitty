/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include "window_ui.h"

#include "brand.h"
#include "options.h"
#include "session.h"
#include "composer.h"
#include "configuration.h"
#include "pane_layout.h"

#include <lib/vterm/listener.h>

#include <std/str/view.h>
#include <std/lib/buffer.h>
#include <std/mem/obj_pool.h>

#include <plt/window.h>

#define Point MacLegacyPoint
#define Rect MacLegacyRect

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#undef Rect
#undef Point

#import <objc/runtime.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

using namespace stl;

namespace {
    struct CsdTabsUi;

    // Where the tabs sit in the title bar and how the active one is cut
    // into it: the notch lifts off the seam by inset, rounds its top
    // corners by radius and flares into the seam by fillet.
    struct TabLayout {
        CGFloat left;
        CGFloat cellWidth;
        CGFloat tabsWidth;
        CGFloat inset;
        CGFloat radius;
        CGFloat fillet;
    };

    // The colors of the well. The fill is the terminal's own background;
    // the shade is the dark cut on the material right at the edge, the
    // glow the lit rim one point further out, the lip the faint line on
    // the well's inner wall, mixed from the terminal's foreground so it
    // shows on any background. The native title bar supplies the
    // material underneath; only the active well and the seam's lip
    // cover it with the terminal's colors.
    struct WellStyle {
        NSColor* fill;
        NSColor* shade;
        NSColor* glow;
        NSColor* lip;
    };
}

// The iTerm2 look, recessed: the title bar itself, split into tabs by
// hairline separators, with the active tab and the terminal below it
// forming one well sunk into the window's material. The view covers the
// tabs only and owns no model - it reads labels and the active index
// through its owner, which outlives it.
// Stay attached even with one tab or a non-titlebar strip.
@interface CsdTabBarView: NSView {
@public
    CsdTabsUi* owner;
}
@end

// The gap between the traffic lights and the first tab: paints its
// share of the seam over the native material. It is a view of
// its own because AppKit decides where the title bar drags the window
// by view frames, not by hit testing - a single strip across the bar
// that refuses to move the window over its tabs refuses everywhere.
@interface CsdSeamView: NSView {
@public
    CsdTabsUi* owner;
}
@end

// The in-window tab strip for the left, right and bottom positions: a
// flipped view along one content edge, reserving its thickness from the
// terminal grid (the composer carries the reservation). Owns no model,
// exactly like the title-bar strip.
@interface TabStripView: NSView {
@public
    CsdTabsUi* owner;
}
@end

// Each menu captures its own tab ID. App-menu actions use the active tab.
@interface PaneMenuActionTarget: NSObject {
@public
    CsdTabsUi* owner;
    u64 tabId;
    u64 paneId;
}
- (void)activate:(id)sender;
@end

// The rename editor's delegate: commit on end-editing, cancel on Esc.
@interface TabRenameTarget: NSObject <NSTextFieldDelegate> {
@public
    CsdTabsUi* owner;
    u64 tabId;
}
- (void)controlTextDidBeginEditing:(NSNotification*)notification;
@end

namespace {
    struct CallSessionsChanged final: public Listener {
        explicit CallSessionsChanged(CsdTabsUi* parent);

        void onListen(void*) override;

        CsdTabsUi* parent;
    };

    struct CallConfigChanged final: public Listener {
        explicit CallConfigChanged(CsdTabsUi* parent);

        void onListen(void*) override;

        CsdTabsUi* parent;
    };

    // Listens to the tab model and mirrors it into the title bar. All
    // AppKit work runs on the main queue: the listener fires on client
    // fibers (the input pump delivers tab chords, the parser fiber
    // delivers titles), and AppKit layout has no business on a fiber
    // stack. The fibers themselves run on the main thread, so the
    // deferred block never races the snapshot it reads.
    struct CsdTabsUi final: WindowUi {
        explicit CsdTabsUi(Composer& composer);

        void project();
        void apply();
        CallSessionsChanged layoutChanged{this};
        void applyTitlebar(NSWindow* window);
        void applyStrip(NSWindow* window);
        void removeTitlebar();
        void removeStripView();
        NSRect stripCellRect(size_t index, NSRect bounds, NSUInteger count) const;
        NSRect stripPlusRect(NSRect bounds, NSUInteger count) const;
        int stripHit(NSPoint point, NSRect bounds, NSUInteger count) const;
        bool stripCloseHit(NSPoint point, NSRect cell) const;
        void tabSelected(size_t index);
        void tabClosed(size_t index);
        void tabOpened();
        void splitActive(bool vertical);
        NSMenu* paneMenuForEvent(NSEvent* event, NSView* view);
        NSMenu* buildMenu(bool forTab, size_t tabIndex, int paneIndex);
        void paneMenuAction(int tag, size_t tabIndex);
        void installAppMenu();
        void applyWindowAppearance(NSWindow* window);
        void beginRename(size_t tabIndex, NSView* view = nil);
        static void installContextMenuHook();
        void endRename(bool commit);
        void openConfigInEditor();
        NSWindow* nativeWindow() const;
        TabLayout layout(CGFloat width) const;
        WellStyle style(NSAppearance* appearance) const;
        void observeWindow(NSWindow* window);
        void stopObservingWindow();
        void redraw();
        void logGeometry(NSWindow* window) const;

        Composer& composer;
        CallSessionsChanged sessionsChanged{this};
        CallConfigChanged configChanged{this};
        TabRenameTarget* renameTarget = nil;
        NSTextField* renameField = nil;
        // The last window-background fill applied for the titlebar, so
        // apply() (which runs on every title change) only touches
        // AppKit state when it actually changes.
        bool translucent = false;
        Color lastWindowBackground{};
        bool windowBackgroundCached = false;
        bool contextMenuAssociated = false;
        // Set while a screen context menu owns the right gesture, so
        // its release is swallowed too instead of reaching the
        // terminal as an orphan.
        bool screenMenuSwallowed = false;
        CsdTabBarView* bar = nil;
        CsdSeamView* seam = nil;
        TabStripView* strip = nil;
        // The projected model snapshot the view draws from; nil hides
        // the strip (a lone session keeps the clean native title).
        NSArray<NSString*>* labels = nil;
        size_t active = 0;
        bool applyPending = false;
        CGFloat tabsLeft = 0;
        id windowObservers[3] = {};
    };

    static bool csdDarkAppearance(NSAppearance* appearance);
    static NSColor* csdColor(Color color, CGFloat alpha);
    static NSColor* csdMix(CGFloat red, CGFloat green, CGFloat blue, CGFloat overRed, CGFloat overGreen, CGFloat overBlue, CGFloat alpha);
}

// The trailing new-tab cell is square-ish; everything left of it is
// split evenly between the tabs. The close glyph answers clicks in a
// fixed leading zone of each tab.
// The CsdTabsUi* the PltView right-button hook reaches through, set
// from apply() once the window exists.
namespace {
    static const char csdContextMenuOwnerKey = 0;

    static const CGFloat csdTabPlusWidth = 34;
    static const CGFloat csdTabCloseZone = 24;

    static bool showsCloseButton(CGFloat width) {
        return width >= 2 * csdTabCloseZone;
    }
    // The in-window strip's thickness per edge, in points. The composer
    // converts the same numbers to framebuffer pixels for the layout inset.
    // For a side strip this doubles as the tab cell's width (cells stack
    // vertically), so it is the label width a side tab gets; it also
    // reserves grid columns, which is why the default stays modest.
    static const CGFloat csdStripSideWidth = 200;
    static const CGFloat csdStripBottomHeight = 30;
    // The notch of the active tab: how far its top sits below the window
    // edge, its top corner radius, and the radius of the flare into the seam.
    static const CGFloat csdTabInset = 5;
    // The top corners and the flare into the seam share one radius, so the
    // notch reads as one curve going in and coming back out.
    static const CGFloat csdTabRadius = 5;
    static const CGFloat csdTabFillet = 5;
}

namespace {
    static bool csdDarkAppearance(NSAppearance* appearance) {
        if (@available(macOS 10.14, *)) {
            NSAppearanceName const name = [appearance bestMatchFromAppearancesWithNames:@[ NSAppearanceNameAqua, NSAppearanceNameDarkAqua ]];
            return [name isEqualToString:NSAppearanceNameDarkAqua];
        }
        return false;
    }

    // sRGB, the space the terminal itself renders in: a calibrated color
    // would land beside the grid it is supposed to continue.
    static NSColor* csdColor(Color color, CGFloat alpha) {
        return [NSColor colorWithSRGBRed:color.red / 255.0 green:color.green / 255.0 blue:color.blue / 255.0 alpha:alpha];
    }

    // An opaque color: the second one laid over the first at alpha.
    static NSColor* csdMix(CGFloat red, CGFloat green, CGFloat blue, CGFloat overRed, CGFloat overGreen, CGFloat overBlue, CGFloat alpha) {
        return [NSColor colorWithSRGBRed:red + (overRed - red) * alpha green:green + (overGreen - green) * alpha blue:blue + (overBlue - blue) * alpha alpha:1.0];
    }
}

CallSessionsChanged::CallSessionsChanged(CsdTabsUi* parent_)
    : parent(parent_)
{
}

void CallSessionsChanged::onListen(void*) {
    parent->project();
}

CallConfigChanged::CallConfigChanged(CsdTabsUi* parent_)
    : parent(parent_)
{
}

void CallConfigChanged::onListen(void*) {
    parent->project();
}

CsdTabsUi::CsdTabsUi(Composer& composer_)
    : composer(composer_)
{
    composer.layoutChangedListeners.pushBack(&layoutChanged);
    composer.sessionsChangedListeners.pushBack(&sessionsChanged);
    // A reload may change the terminal colors or the seam's lip.
    composer.configChangedListeners.pushBack(&configChanged);
    installAppMenu();
}

NSWindow* CsdTabsUi::nativeWindow() const {
    if (composer.window == nullptr) {
        return nil;
    }
    return (__bridge NSWindow*)(composer.window->renderContext().window);
}

TabLayout CsdTabsUi::layout(CGFloat width) const {
    TabLayout result;
    result.left = tabsLeft;
    result.tabsWidth = width - tabsLeft - csdTabPlusWidth;
    if (result.tabsWidth < 0) {
        result.tabsWidth = 0;
    }
    const NSUInteger count = labels.count;
    result.cellWidth = count == 0 ? 0 : result.tabsWidth / (CGFloat)(count);
    // A narrow cell keeps its notch a notch: the curves shrink before
    // they could cross each other.
    const CGFloat quarter = result.cellWidth / 4;
    result.inset = csdTabInset;
    result.radius = csdTabRadius < quarter ? csdTabRadius : quarter;
    result.fillet = csdTabFillet < quarter ? csdTabFillet : quarter;
    return result;
}

WellStyle CsdTabsUi::style(NSAppearance* appearance) const {
    const bool dark = csdDarkAppearance(appearance);
    const Color bg = composer.opts->vt.bg;
    const Color fg = composer.opts->vt.fg;
    const CGFloat shadeAlpha = dark ? 0.6 : 0.2;
    const CGFloat glowAlpha = dark ? 0.1 : 0.6;
    WellStyle result;
    result.fill = csdColor(bg, 1.0);
    result.shade = [NSColor colorWithSRGBRed:0 green:0 blue:0 alpha:shadeAlpha];
    result.glow = [NSColor colorWithSRGBRed:1 green:1 blue:1 alpha:glowAlpha];
    result.lip = csdMix(bg.red / 255.0, bg.green / 255.0, bg.blue / 255.0, fg.red / 255.0, fg.green / 255.0, fg.blue / 255.0, 0.07);
    return result;
}

void CsdTabsUi::project() {
    SessionSet* const sessions = composer.sessions;
    if (sessions == nullptr || composer.window == nullptr) {
        return;
    }
    const size_t count = sessions->count();
    NSMutableArray<NSString*>* next = nil;
    if (count >= 2) {
        next = [NSMutableArray arrayWithCapacity:(NSUInteger)(count)];
        for (size_t at = 0; at < count; ++at) {
            // A tab whose shell never set a title shows the brand name,
            // like a fresh window does.
            StringView title = sessions->title(at);
            if (title.length() == 0) {
                title = composer.brand->displayName();
            }
            Buffer label(title);
            NSString* const text = [NSString stringWithUTF8String:label.cStr()];
            [next addObject:text ?: @""];
        }
    }
    [next retain];
    [labels release];
    labels = next;
    active = sessions->activeIndex();
    if (applyPending) {
        return;
    }
    applyPending = true;
    dispatch_async(dispatch_get_main_queue(), ^{
      apply();
    });
}

void CsdTabsUi::apply() {
    applyPending = false;
    NSWindow* const window = nativeWindow();
    if (window == nil) {
        if (composer.opts->vt.verbose) {
            fprintf(stderr, "%s: tabs: no native window in the render context\n", composer.brand->identifierCString());
        }
        return;
    }
    if (!contextMenuAssociated) {
        contextMenuAssociated = true;
        objc_setAssociatedObject(window.contentView, &csdContextMenuOwnerKey, (id)(this), OBJC_ASSOCIATION_ASSIGN);
        installContextMenuHook();
    }
    applyWindowAppearance(window);
    if (labels && composer.opts->tabPosition != TabPosition::Top) {
        const bool bottom = composer.opts->tabPosition == TabPosition::Bottom;
        composer.setTabStrip(composer.opts->tabPosition, bottom ? csdStripBottomHeight : csdStripSideWidth, 0);
    } else {
        composer.setTabStrip(TabPosition::Top, 0, 0);
    }
    if (composer.opts->tabPosition != TabPosition::Top) {
        // The title bar keeps the strip only at the top; the other edges
        // carry their own view inside the content.
        removeTitlebar();
        if (labels == nil) {
            removeStripView();
        } else {
            applyStrip(window);
        }
        return;
    }
    removeStripView();
    if (labels == nil) {
        removeTitlebar();
        return;
    }
    applyTitlebar(window);
}

void CsdTabsUi::removeTitlebar() {
    if (bar != nil) {
        if (renameField.superview == bar) {
            endRename(false);
        }
        [bar removeFromSuperview];
        [bar release];
        bar = nil;
        [seam removeFromSuperview];
        [seam release];
        seam = nil;
        if (NSWindow* const window = nativeWindow()) {
            if (@available(macOS 11.0, *)) {
                window.titlebarSeparatorStyle = NSTitlebarSeparatorStyleAutomatic;
            }
        }
    }
    if (strip == nil) {
        stopObservingWindow();
    }
}

void CsdTabsUi::removeStripView() {
    if (strip != nil) {
        if (renameField.superview == strip) {
            endRename(false);
        }
        [strip removeFromSuperview];
        [strip release];
        strip = nil;
    }
    if (bar == nil) {
        stopObservingWindow();
    }
}

void CsdTabsUi::applyStrip(NSWindow* window) {
    NSView* const content = window.contentView;
    if (content == nil) {
        return;
    }
    const TabPosition position = composer.opts->tabPosition;
    const CGFloat thickness = position == TabPosition::Bottom ? csdStripBottomHeight : csdStripSideWidth;
    if (strip == nil) {
        strip = [[TabStripView alloc] initWithFrame:NSZeroRect];
        strip->owner = this;
        [content addSubview:strip];
    }
    // Keep the strip glued to its edge across content resizes (the mask
    // is refreshed every apply: the position can change under a live
    // strip via config reload). The bottom edge's flexible margin
    // flips with the superview.
    if (position == TabPosition::Left) {
        strip.autoresizingMask = NSViewHeightSizable;
    } else if (position == TabPosition::Right) {
        strip.autoresizingMask = NSViewMinXMargin | NSViewHeightSizable;
    } else {
        strip.autoresizingMask = NSViewWidthSizable | ([content isFlipped] ? NSViewMinYMargin : NSViewMaxYMargin);
    }
    const NSRect bounds = content.bounds;
    NSRect frame;
    if (position == TabPosition::Left) {
        frame = NSMakeRect(bounds.origin.x, bounds.origin.y, thickness, bounds.size.height);
    } else if (position == TabPosition::Right) {
        frame = NSMakeRect(NSMaxX(bounds) - thickness, bounds.origin.y, thickness, bounds.size.height);
    } else {
        frame = NSMakeRect(bounds.origin.x, [content isFlipped] ? NSMaxY(bounds) - thickness : bounds.origin.y, bounds.size.width, thickness);
    }
    strip.frame = frame;

    if (windowObservers[0] == nil) {
        observeWindow(window);
    }
    strip.needsDisplay = YES;
}

bool CsdTabsUi::stripCloseHit(NSPoint point, NSRect cell) const {
    const TabPosition position = composer.opts->tabPosition;
    if (position == TabPosition::Left || position == TabPosition::Right) {
        return point.x > NSMaxX(cell) - csdTabCloseZone;
    }
    return showsCloseButton(NSWidth(cell)) && point.x - cell.origin.x < csdTabCloseZone;
}

namespace {
    // A strip cell keeps a fixed size and packs from the start edge;
    // cells only shrink when the strip itself cannot hold them all.
    constexpr CGFloat csdStripCellHeight = 28;
    constexpr CGFloat csdStripCellWidth = 220;

    static CGFloat stripCellMain(NSRect bounds, NSUInteger count, bool vertical, CGFloat preferred) {
        if (count == 0) {
            return preferred;
        }
        const CGFloat available = (vertical ? bounds.size.height : bounds.size.width) - csdTabPlusWidth;
        const CGFloat packed = available / (CGFloat)(count);
        return packed < preferred ? (packed > 0 ? packed : preferred) : preferred;
    }
}

NSRect CsdTabsUi::stripCellRect(size_t index, NSRect bounds, NSUInteger count) const {
    if (count == 0) {
        return NSZeroRect;
    }
    const TabPosition position = composer.opts->tabPosition;
    if (position == TabPosition::Left || position == TabPosition::Right) {
        const CGFloat cellHeight = stripCellMain(bounds, count, true, csdStripCellHeight);
        return NSMakeRect(bounds.origin.x, bounds.origin.y + cellHeight * (CGFloat)(index), bounds.size.width, cellHeight);
    }
    const CGFloat cellWidth = stripCellMain(bounds, count, false, csdStripCellWidth);
    return NSMakeRect(bounds.origin.x + cellWidth * (CGFloat)(index), bounds.origin.y, cellWidth, bounds.size.height);
}

NSRect CsdTabsUi::stripPlusRect(NSRect bounds, NSUInteger count) const {
    const TabPosition position = composer.opts->tabPosition;
    if (position == TabPosition::Left || position == TabPosition::Right) {
        const CGFloat cellHeight = stripCellMain(bounds, count, true, csdStripCellHeight);
        const CGFloat y = bounds.origin.y + cellHeight * (CGFloat)(count);
        const CGFloat remaining = NSMaxY(bounds) - y;
        // The plus cell is one cell tall right after the last tab; the
        // rest of the strip stays empty instead of centering the glyph
        // in the remaining void.
        return NSMakeRect(bounds.origin.x, y, bounds.size.width, remaining < csdStripCellHeight ? remaining : csdStripCellHeight);
    }
    const CGFloat cellWidth = stripCellMain(bounds, count, false, csdStripCellWidth);
    const CGFloat x = bounds.origin.x + cellWidth * (CGFloat)(count);
    const CGFloat remaining = NSMaxX(bounds) - x;
    return NSMakeRect(x, bounds.origin.y, remaining < csdTabPlusWidth ? remaining : csdTabPlusWidth, bounds.size.height);
}

int CsdTabsUi::stripHit(NSPoint point, NSRect bounds, NSUInteger count) const {
    if (count == 0) {
        return -2;
    }
    if (NSPointInRect(point, stripPlusRect(bounds, count))) {
        return -1;
    }
    for (NSUInteger at = 0; at < count; ++at) {
        if (NSPointInRect(point, stripCellRect(at, bounds, count))) {
            return (int)(at);
        }
    }
    return -2;
}

static NSView* titlebarContainer(NSWindow* window) {
    NSButton* const zoom = [window standardWindowButton:NSWindowZoomButton];
    NSView* titlebar = zoom != nil ? zoom.superview : nil;
    // The strip wants a view spanning the whole title bar. The zoom
    // button's parent is that view on the releases seen so far; should
    // a release keep the buttons in a narrower box of their own, climb
    // until the view is as wide as the window, stopping short of the
    // frame itself.
    NSView* const frameView = window.contentView.superview;
    while (titlebar != nil && titlebar != frameView && titlebar.superview != frameView && titlebar.bounds.size.width < window.contentView.bounds.size.width) {
        titlebar = titlebar.superview;
    }
    return titlebar;
}

void CsdTabsUi::applyTitlebar(NSWindow* window) {
    NSButton* const zoom = [window standardWindowButton:NSWindowZoomButton];
    NSView* const titlebar = titlebarContainer(window);
    if (titlebar == nil) {
        if (composer.opts->vt.verbose) {
            fprintf(stderr, "%s: tabs: no titlebar container to draw into\n", composer.brand->identifierCString());
        }
        return;
    }
    // Only a direct child of the title bar can order the strip below the
    // buttons; from a wider ancestor the strip goes in at the bottom.
    NSView* const buttons = zoom.superview == titlebar ? zoom : nil;
    // The gap before the first tab keeps dragging the window natively,
    // double-click zoom included: it belongs to the seam view, which
    // lets the window move; the tab strip does not.
    tabsLeft = NSMaxX([zoom.superview convertRect:zoom.frame toView:titlebar]) + 56;
    // AppKit can host the buttons directly in the window frame.
    // In that case only the region above the content belongs to us.
    const bool inFrame = titlebar == window.contentView.superview;
    NSRect bounds = titlebar.bounds;
    if (inFrame) {
        const NSRect content = window.contentView.frame;
        const CGFloat top = titlebar.isFlipped ? NSMinY(content) : NSMaxY(content);
        bounds.size.height = MAX(0, titlebar.isFlipped ? top - NSMinY(bounds) : NSMaxY(bounds) - top);
        if (!titlebar.isFlipped) {
            bounds.origin.y = top;
        }
    }
    const NSRect frame = NSMakeRect(tabsLeft, NSMinY(bounds), MAX(0, NSWidth(bounds) - tabsLeft), NSHeight(bounds));
    const NSRect seamFrame = NSMakeRect(0, NSMinY(bounds), tabsLeft, NSHeight(bounds));
    if (bar && bar.superview != titlebar) {
        removeTitlebar();
    }
    const auto verticalMask = inFrame ? (titlebar.isFlipped ? NSViewMaxYMargin : NSViewMinYMargin) : NSViewHeightSizable;
    if (bar == nil) {
        seam = [[CsdSeamView alloc] initWithFrame:seamFrame];
        seam.autoresizingMask = NSViewMaxXMargin | verticalMask;
        seam->owner = this;
        bar = [[CsdTabBarView alloc] initWithFrame:frame];
        bar.autoresizingMask = NSViewWidthSizable | verticalMask;
        bar->owner = this;
        // Below the traffic lights: the seam runs under them, the
        // buttons stay on top.
        [titlebar addSubview:seam positioned:NSWindowBelow relativeTo:buttons];
        [titlebar addSubview:bar positioned:NSWindowBelow relativeTo:buttons];
        // AppKit keeps drawing the native title bar. Our views overlay
        // only the tabs and their seam; hiding the window title does
        // not replace the material or change the frame's transparency.
        if (@available(macOS 11.0, *)) {
            window.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
        }
        if (composer.opts->vt.verbose) {
            fprintf(stderr, "%s: tabs: strip installed over the title bar\n", composer.brand->identifierCString());
        }
    } else {
        bar.frame = frame;
        seam.frame = seamFrame;
    }
    if (windowObservers[0] == nil) {
        observeWindow(window);
    }
    redraw();
    if (composer.opts->vt.verbose) {
        logGeometry(window);
    }
}

namespace {
    static void csdLogSubtree(const char* prefix, NSView* view, int depth) {
        const NSRect frame = view.frame;
        const NSRect bounds = view.bounds;
        fprintf(stderr, "%s: tabs: %*s%s frame=(%g,%g %gx%g) bounds=(%g,%g %gx%g)%s\n", prefix, depth * 2, "", view.className.UTF8String, frame.origin.x, frame.origin.y, frame.size.width, frame.size.height, bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height, view.hidden ? " hidden" : "");
        if (depth >= 3) {
            return;
        }
        for (NSView* child in view.subviews) {
            csdLogSubtree(prefix, child, depth + 1);
        }
    }
}

// Everything the seam depends on, for a bug report from a machine this
// code cannot be run on: where the title bar, its container and the
// content view actually sit, and what AppKit put between them.
void CsdTabsUi::logGeometry(NSWindow* window) const {
    const char* const prefix = composer.brand->identifierCString();
    const NSRect frame = window.frame;
    const NSRect content = window.contentView.frame;
    const NSRect layout = window.contentLayoutRect;
    fprintf(stderr, "%s: tabs: window frame=(%g,%g %gx%g) scale=%g content frame=(%g,%g %gx%g) contentLayoutRect=(%g,%g %gx%g) border=%u (frame layer corner radius %g) macOS %ld.%ld\n", prefix, frame.origin.x, frame.origin.y, frame.size.width, frame.size.height, window.backingScaleFactor, content.origin.x, content.origin.y, content.size.width, content.size.height, layout.origin.x, layout.origin.y, layout.size.width, layout.size.height, (unsigned)(composer.opts->border), window.contentView.superview.layer.cornerRadius, (long)(NSProcessInfo.processInfo.operatingSystemVersion.majorVersion), (long)(NSProcessInfo.processInfo.operatingSystemVersion.minorVersion));
    NSView* titlebar = bar.superview;
    NSView* root = titlebar;
    while (root.superview != nil && root.superview != window.contentView.superview) {
        root = root.superview;
    }
    if (root != nil) {
        csdLogSubtree(prefix, root, 0);
    }
    if (titlebar != nil) {
        const NSRect inWindow = [titlebar convertRect:titlebar.bounds toView:nil];
        fprintf(stderr, "%s: tabs: titlebar in window coordinates=(%g,%g %gx%g)\n", prefix, inWindow.origin.x, inWindow.origin.y, inWindow.size.width, inWindow.size.height);
    }
}

void CsdTabsUi::observeWindow(NSWindow* window) {
    NSView* const content = window.contentView;
    if (content == nil) {
        return;
    }
    // The active tab's position depends on the whole window width, so
    // both title bar views repaint in the content resize transaction.
    content.postsFrameChangedNotifications = YES;
    const auto observe = [&](NSString* name, id object) {
        return [[NSNotificationCenter.defaultCenter addObserverForName:name
                                                                object:object
                                                                 queue:nil
                                                            usingBlock:^(NSNotification* note) {
                                                              (void)note;
                                                              redraw();
                                                            }] retain];
    };
    windowObservers[0] = observe(NSViewFrameDidChangeNotification, content);
    windowObservers[1] = observe(NSWindowDidEnterFullScreenNotification, window);
    windowObservers[2] = observe(NSWindowDidExitFullScreenNotification, window);
}

void CsdTabsUi::stopObservingWindow() {
    for (id& observer : windowObservers) {
        if (observer != nil) {
            [NSNotificationCenter.defaultCenter removeObserver:observer];
            [observer release];
            observer = nil;
        }
    }
}

void CsdTabsUi::redraw() {
    // The two well views exist only while the strip sits on the top
    // edge; every other position draws into the strip view alone.
    if (bar != nil) {
        bar.needsDisplay = YES;
        seam.needsDisplay = YES;
    }
    if (strip != nil) {
        // A content resize moves the strip's edge: refit the frame (and
        // the reservation, unchanged) before repainting.
        if (NSWindow* const window = nativeWindow()) {
            applyStrip(window);
            return;
        }
        strip.needsDisplay = YES;
    }
}

void CsdTabsUi::tabSelected(size_t index) {
    SessionSet* const sessions = composer.sessions;
    if (sessions == nullptr || index >= sessions->count()) {
        return;
    }
    sessions->activate(index);
    composer.window->requestFrame();
}

void CsdTabsUi::tabClosed(size_t index) {
    SessionSet* const sessions = composer.sessions;
    if (sessions == nullptr || index >= sessions->count()) {
        return;
    }
    if (sessions->close(index)) {
        composer.window->requestFrame();
    } else {
        // The strip only shows with two or more tabs, so this is
        // unreachable in practice; the chord path's semantics anyway.
        composer.window->requestClose();
    }
}

void CsdTabsUi::tabOpened() {
    if (composer.sessions == nullptr) {
        return;
    }
    // Use the same recoverable spawn path as the new-tab chord.
    composer.publishAction(composer.newTabListeners);
}

void CsdTabsUi::splitActive(bool vertical) {
    // The chords' listeners own the recoverable split path (a failed PTY
    // spawn is logged there, not thrown into AppKit), so the menus go
    // through them rather than calling SessionSet::split*() directly.
    composer.publishAction(vertical ? composer.splitVerticalListeners : composer.splitHorizontalListeners);
}

namespace {
    // Menu item tags for paneMenuAction().
    constexpr int paneMenuSplitRight = 1;
    constexpr int paneMenuSplitDown = 2;
    constexpr int paneMenuClosePane = 3;
    constexpr int paneMenuNewTab = 4;
    constexpr int paneMenuCloseTab = 5;
    constexpr int paneMenuRenameTab = 6;
    constexpr int paneMenuEditConfig = 8;
    enum MenuAction {
        closeCurrent = 9, copyText, pasteText, increaseFont, decreaseFont,
        resetFont, previousTab, nextTab, previousPane, nextPane
    };
}

void CsdTabsUi::paneMenuAction(int tag, size_t tabIndex) {
    SessionSet* const sessions = composer.sessions;
    if (sessions == nullptr) {
        return;
    }
    // The app-menu items carry no tab: they act on the active one.
    const size_t wanted = tabIndex == (size_t)(-1) ? sessions->activeIndex() : tabIndex;
    switch (tag) {
        case closeCurrent:
            composer.publishAction(composer.closeTabListeners);
            break;
        case copyText:
        case pasteText:
            composer.publishAction(tag == copyText ? composer.copyListeners : composer.pasteListeners);
            break;
        case increaseFont:
            composer.publishAction(composer.fontIncListeners);
            break;
        case decreaseFont:
            composer.publishAction(composer.fontDecListeners);
            break;
        case resetFont:
            composer.publishAction(composer.fontResetListeners);
            break;
        case previousTab:
        case nextTab:
            composer.publishAction(tag == previousTab ? composer.prevTabListeners : composer.nextTabListeners);
            break;
        case previousPane:
        case nextPane:
            composer.publishAction(tag == previousPane ? composer.focusPanePreviousListeners : composer.focusPaneNextListeners);
            break;
        case paneMenuSplitRight:
        case paneMenuSplitDown:
            // Splits act on the active tab, so a background tab's menu
            // lands there first - the user sees the pane they asked for.
            if (wanted < sessions->count() && wanted != sessions->activeIndex()) {
                tabSelected(wanted);
            }
            splitActive(tag == paneMenuSplitRight);
            break;
        case paneMenuClosePane:
            if (sessions->closeFocusedPane()) {
                composer.window->requestFrame();
            } else {
                composer.window->requestClose();
            }
            break;
        case paneMenuNewTab:
            tabOpened();
            break;
        case paneMenuCloseTab:
            tabClosed(wanted);
            break;
        case paneMenuEditConfig:
            openConfigInEditor();
            break;
        case paneMenuRenameTab: {
            if (wanted >= sessions->count()) {
                break;
            }
            if (wanted != sessions->activeIndex()) {
                tabSelected(wanted);
            }
            beginRename(wanted);
            break;
        }
        default:
            break;
    }
}

namespace {
    static void addMenuItem(NSMenu* menu, PaneMenuActionTarget* target, NSString* title, int tag, BOOL enabled, NSString* key, NSEventModifierFlags modifiers, NSInteger index = -1) {
        NSMenuItem* const item = [[NSMenuItem alloc] initWithTitle:title action:@selector(activate:) keyEquivalent:key];
        // NSMenuItem's target is weak, so representedObject (strong) is
        // what keeps the target alive for the item's lifetime.
        item.representedObject = target;
        item.target = target;
        item.tag = tag;
        item.enabled = enabled;
        item.keyEquivalentModifierMask = modifiers;
        [menu insertItem:item atIndex:index < 0 ? menu.numberOfItems : index];
        [item release];
    }
}

NSMenu* CsdTabsUi::buildMenu(bool forTab, size_t tabIndex, int paneIndex) {
    NSMenu* const menu = [[NSMenu alloc] initWithTitle:@""];
    PaneMenuActionTarget* const target = [[PaneMenuActionTarget alloc] init];
    target->owner = this;
    target->tabId = composer.sessions ? composer.sessions->tabId(tabIndex) : 0;
    const auto addItem = [&](NSString* title, int tag, BOOL enabled, NSString* key, NSEventModifierFlags modifiers) {
        addMenuItem(menu, target, title, tag, enabled, key, modifiers);
    };
    SessionSet* const sessions = composer.sessions;
    const size_t tabCount = sessions != nullptr ? sessions->count() : 0;
    // The pane the split items would act on: the clicked one, or the
    // focused pane of the tab the menu belongs to when the menu has no
    // clicked pane (the tab strip, the app menu). Only the active tab's
    // panes are resolvable; a background tab's menu stays enabled
    // rather than guess.
    VisiblePane pane;
    bool havePane = false;
    if (sessions != nullptr) {
        if (!forTab && paneIndex >= 0) {
            havePane = sessions->visiblePane((size_t)(paneIndex), pane);
        } else if ((forTab ? tabIndex : sessions->activeIndex()) == sessions->activeIndex()) {
            for (size_t at = 0; at < sessions->visiblePaneCount() && !havePane; ++at) {
                VisiblePane candidate;
                if (sessions->visiblePane(at, candidate) && candidate.focused) {
                    pane = candidate;
                    havePane = true;
                }
            }
        }
    }
    if (!forTab && havePane) {
        target->paneId = pane.id;
    }
    const u16 minimum = PaneLayout::minimumCells;
    if (!forTab || tabIndex < tabCount) {
        const BOOL splitRight = !havePane || pane.columns >= 2 * minimum + 1;
        const BOOL splitDown = !havePane || pane.rows >= 2 * minimum + 1;
        addItem(@"Split Right", paneMenuSplitRight, splitRight, @"d", NSEventModifierFlagCommand);
        addItem(@"Split Down", paneMenuSplitDown, splitDown, @"d", NSEventModifierFlagCommand | NSEventModifierFlagShift);
    }
    if (forTab) {
        [menu addItem:[NSMenuItem separatorItem]];
        addItem(@"New Tab", paneMenuNewTab, YES, @"t", NSEventModifierFlagCommand);
        if (tabIndex < tabCount) {
            addItem(@"Rename Tab\u2026", paneMenuRenameTab, YES, @"", 0);
            addItem(@"Close Tab", paneMenuCloseTab, YES, @"", 0);
        }
    } else {
        [menu addItem:[NSMenuItem separatorItem]];
        const BOOL closeEnabled = sessions != nullptr && sessions->visiblePaneCount() > 1;
        addItem(@"Close Pane", paneMenuClosePane, closeEnabled, @"w", NSEventModifierFlagCommand | NSEventModifierFlagOption);
    }
    [target release];
    return menu;
}

void CsdTabsUi::installAppMenu() {
    NSMenu* const mainMenu = NSApp.mainMenu;
    if (mainMenu == nil) {
        return;
    }
    // Install once per process: a main menu that already carries a Tab
    // item belongs to a host that built its own, so leave it alone.
    for (NSMenuItem* const item in mainMenu.itemArray) {
        if ([item.title isEqualToString:@"Tab"]) {
            return;
        }
    }
    PaneMenuActionTarget* const target = [[PaneMenuActionTarget alloc] init];
    target->owner = this;
    target->tabId = 0;
    const auto cmd = NSEventModifierFlagCommand;
    const auto shift = cmd | NSEventModifierFlagShift;
    const auto option = cmd | NSEventModifierFlagOption;
    auto section = [&](NSString* title) {
        NSMenuItem* header = [mainMenu addItemWithTitle:title action:nil keyEquivalent:@""];
        header.submenu = [[[NSMenu alloc] initWithTitle:title] autorelease];
        return header.submenu;
    };
    auto action = [&](NSMenu* menu, NSString* title, int tag, NSString* key, NSEventModifierFlags modifiers) {
        addMenuItem(menu, target, title, tag, YES, key, modifiers);
    };

    // Keep About, Hide and Quit supplied by the platform. Insert preferences
    // just after About so both brands follow the macOS application menu.
    NSMenu* app = mainMenu.itemArray.firstObject.submenu;
    if (app) {
        NSInteger position = MIN(2, app.numberOfItems);
        addMenuItem(app, target, @"Open Configuration File…", paneMenuEditConfig, YES, @"", 0, position++);
        [app insertItem:[NSMenuItem separatorItem] atIndex:position];
    }

    NSMenu* file = section(@"File");
    action(file, @"New Tab", paneMenuNewTab, @"t", cmd);
    [file addItem:[NSMenuItem separatorItem]];
    action(file, @"Close", closeCurrent, @"w", cmd);

    NSMenu* edit = section(@"Edit");
    [edit addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [edit addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"];
    [edit addItem:[NSMenuItem separatorItem]];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    action(edit, @"Copy", copyText, @"c", cmd);
    action(edit, @"Paste", pasteText, @"v", cmd);
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];

    NSMenu* view = section(@"View");
    action(view, @"Increase Font Size", increaseFont, @"=", cmd);
    action(view, @"Decrease Font Size", decreaseFont, @"-", cmd);
    action(view, @"Reset Font Size", resetFont, @"0", cmd);
    [view addItem:[NSMenuItem separatorItem]];
    NSMenuItem* fullscreen = [view addItemWithTitle:@"Enter Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"];
    fullscreen.keyEquivalentModifierMask = cmd | NSEventModifierFlagControl;

    NSMenu* tabs = section(@"Tab");
    action(tabs, @"Previous Tab", previousTab, @"[", shift);
    action(tabs, @"Next Tab", nextTab, @"]", shift);
    [tabs addItem:[NSMenuItem separatorItem]];
    action(tabs, @"Rename Tab…", paneMenuRenameTab, @"", 0);
    [tabs addItem:[NSMenuItem separatorItem]];
    action(tabs, @"Close Tab", paneMenuCloseTab, @"", 0);

    NSMenu* panes = section(@"Pane");
    action(panes, @"Split Right", paneMenuSplitRight, @"d", cmd);
    action(panes, @"Split Down", paneMenuSplitDown, @"d", shift);
    [panes addItem:[NSMenuItem separatorItem]];
    action(panes, @"Previous Pane", previousPane, @"[", shift | NSEventModifierFlagOption);
    action(panes, @"Next Pane", nextPane, @"]", shift | NSEventModifierFlagOption);
    [panes addItem:[NSMenuItem separatorItem]];
    action(panes, @"Close Pane", paneMenuClosePane, @"w", option);

    NSMenu* window = section(@"Window");
    [window addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [window addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
    [window addItem:[NSMenuItem separatorItem]];
    [window addItemWithTitle:@"Bring All to Front" action:@selector(arrangeInFront:) keyEquivalent:@""];
    NSApp.windowsMenu = window;
    [target release];
}

void CsdTabsUi::applyWindowAppearance(NSWindow* window) {
    const Color bg = composer.opts->vt.bg;
    const bool transparent = false;
    if (windowBackgroundCached && lastWindowBackground == bg && translucent == transparent) {
        return;
    }
    windowBackgroundCached = true;
    lastWindowBackground = bg;
    window.titlebarAppearsTransparent = NO;
    translucent = transparent;
    window.backgroundColor = transparent ? NSColor.clearColor : csdColor(bg, 1.0);
}

void CsdTabsUi::beginRename(size_t tabIndex, NSView* view) {
    SessionSet* const sessions = composer.sessions;
    if (sessions == nullptr || tabIndex >= sessions->count()) {
        return;
    }
    if (view == nil) {
        view = strip != nil ? (NSView*)(strip) : (NSView*)(bar);
        if (view == nil) {
            view = nativeWindow().contentView;
        }
    }
    NSWindow* const window = view.window;
    if (window == nil) {
        return;
    }
    NSRect rect;
    NSAutoresizingMaskOptions autoresizing = NSViewWidthSizable | NSViewHeightSizable;
    if (view == strip) {
        rect = stripCellRect(tabIndex, strip.bounds, labels.count);
    } else if (view == bar) {
        const TabLayout tabs = layout(bar.frame.size.width + bar.frame.origin.x);
        rect = NSMakeRect(tabs.cellWidth * (CGFloat)(tabIndex), 2, tabs.cellWidth, bar.bounds.size.height - 4);
    } else {
        // With a single tab, place the editor below the window controls.
        const NSRect content = NSIntersectionRect(view.bounds, [view convertRect:window.contentLayoutRect fromView:nil]);
        constexpr CGFloat margin = 8;
        constexpr CGFloat height = 24;
        const CGFloat y = view.isFlipped ? NSMinY(content) + margin : NSMaxY(content) - margin - height;
        rect = NSMakeRect(NSMinX(content) + margin, y, NSWidth(content) - 2 * margin, height);
        autoresizing = NSViewWidthSizable | (view.isFlipped ? NSViewMaxYMargin : NSViewMinYMargin);
    }
    if (rect.size.width <= 0 || rect.size.height <= 0) {
        return;
    }
    endRename(false);
    if (renameTarget == nil) {
        renameTarget = [[TabRenameTarget alloc] init];
        renameTarget->owner = this;
    }
    renameTarget->tabId = sessions->tabId(tabIndex);
    NSTextField* const field = [[NSTextField alloc] initWithFrame:rect];
    field.delegate = renameTarget;
    field.font = [NSFont titleBarFontOfSize:0];
    // The editor draws with the theme's colors, like every other glyph
    // the app shows: AppKit's label color is invisible against light
    // themes and needlessly foreign against dark ones.
    field.textColor = csdColor(composer.opts->vt.fg, 1.0);
    field.bordered = NO;
    field.focusRingType = NSFocusRingTypeNone;
    field.drawsBackground = YES;
    ((NSTextFieldCell*)(field.cell)).backgroundColor = style(view.effectiveAppearance).fill;
    field.autoresizingMask = autoresizing;
    const StringView current = sessions->title(tabIndex);
    Buffer text(current);
    field.stringValue = [NSString stringWithUTF8String:text.cStr()] ?: @"";
    [view addSubview:field];
    renameField = field;
    [window makeFirstResponder:field];
    // Deferred: on a double-click the gesture's own mouse-up reaches
    // the fresh field editor right after this returns and resets the
    // caret to the click point, leaving typed text appended to the
    // old title instead of replacing it. Selecting on the next main
    // queue turn lands after that mouse-up has been absorbed.
    dispatch_async(dispatch_get_main_queue(), ^{
      if (renameField == field) {
          NSText* const editor = field.currentEditor;
          [editor setSelectedRange:NSMakeRange(0, editor.string.length)];
      }
    });
}

void CsdTabsUi::endRename(bool commit) {
    NSTextField* const field = renameField;
    if (field == nil) {
        return;
    }
    renameField = nil;
    const u64 tabId = renameTarget != nil ? renameTarget->tabId : 0;
    // Retain the text across the field's release below, and autorelease
    // the field itself: endRename runs inside controlTextDidEndEditing,
    // where AppKit may still touch the field after the delegate returns.
    NSString* value = nil;
    if (commit) {
        value = [field.stringValue retain];
    }
    field.delegate = nil;
    if (!commit && field.currentEditor != nil) {
        NSWindow* const window = field.window;
        [field abortEditing];
        [window makeFirstResponder:window.contentView];
    }
    [field removeFromSuperview];
    [field autorelease];
    if (value != nil && tabId && composer.sessions != nullptr) {
        Buffer title;
        const NSUInteger length = [value lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
        if (length != 0) {
            title.append([value UTF8String], length);
        }
        const size_t index = composer.sessions->indexForTab(tabId);
        if (index < composer.sessions->count()) {
            composer.sessions->renameTab(index, StringView(title));
        }
    }
    [value release];
}

void CsdTabsUi::openConfigInEditor() {
    // The file this process loaded (Options records the resolution:
    // -config, else XDG, else $HOME/.config/<id>/<id>.toml), so the
    // editor always opens the live config, never a lookalike. The path
    // is copied into local storage because cStr() below terminates it in
    // place and the option's own buffer must stay untouched.
    Buffer storage;
    if (composer.opts->configPath.empty()) {
        NSDictionary* const environment = [[NSProcessInfo processInfo] environment];
        NSString* const xdg = environment[@"XDG_CONFIG_HOME"];
        NSString* const home = xdg != nil && xdg.length != 0 ? nil : environment[@"HOME"];
        NSString* const root = xdg != nil && xdg.length != 0 ? xdg : home;
        if (root == nil || root.length == 0) {
            return;
        }
        NSString* const identifier = [NSString stringWithUTF8String:composer.brand->identifierCString()];
        NSString* const resolved = xdg != nil && xdg.length != 0 ? [[NSString alloc] initWithFormat:@"%@/%@/%@.toml", root, identifier, identifier] : [[NSString alloc] initWithFormat:@"%@/.config/%@/%@.toml", root, identifier, identifier];
        storage.append([resolved UTF8String], [resolved lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
        [resolved release];
    } else {
        storage.append(composer.opts->configPath.data(), composer.opts->configPath.length());
    }
    NSString* const pathString = [NSString stringWithUTF8String:storage.cStr()];
    if (pathString == nil) {
        return;
    }
    NSFileManager* const files = [NSFileManager defaultManager];
    NSString* const directory = [pathString stringByDeletingLastPathComponent];
    NSError* error = nil;
    if (directory.length != 0 && ![files fileExistsAtPath:directory] && ![files createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:&error]) {
        if (composer.opts->vt.verbose) {
            fprintf(stderr, "%s: tabs: cannot create config directory %s\n", composer.brand->identifierCString(), directory.UTF8String);
        }
        return;
    }
    // Create the file when it is missing. O_EXCL makes the existence
    // check and the creation one step, so a config another process has
    // just created is opened, never truncated to the empty template.
    const int created = ::open(pathString.UTF8String, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (created >= 0) {
        ::close(created);
    } else if (errno != EEXIST) {
        if (composer.opts->vt.verbose) {
            fprintf(stderr, "%s: tabs: cannot create config file %s: %s\n", composer.brand->identifierCString(), pathString.UTF8String, strerror(errno));
        }
        return;
    }
    NSURL* const url = [NSURL fileURLWithPath:pathString];
    if (![[NSWorkspace sharedWorkspace] openURL:url]) {
        NSURL* const textEdit = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:@"com.apple.TextEdit"];
        if (textEdit != nil) {
            NSWorkspaceOpenConfiguration* const configuration = [NSWorkspaceOpenConfiguration configuration];
            [[NSWorkspace sharedWorkspace] openURLs:@[ url ] withApplicationAtURL:textEdit configuration:configuration completionHandler:nil];
        }
    }
}

namespace {
    // AppKit hands a point in bottom-up view coordinates; every pointer
    // consumer in the terminal (prepareContextMenu, the pointer paths in
    // platform_cocoa.mm) speaks window framebuffer pixels with the origin
    // at the top-left corner. PltView is not flipped, so flip here and then
    // scale to backing pixels. This is the one place the chrome does that
    // conversion; keep it in step with WindowImpl::pointerPosition.
    static NSPoint windowFramebufferPoint(NSEvent* event, NSView* view) {
        NSPoint point = [view convertPoint:event.locationInWindow fromView:nil];
        point.y = view.bounds.size.height - point.y;
        return [view convertPointToBacking:point];
    }
}

NSMenu* CsdTabsUi::paneMenuForEvent(NSEvent* event, NSView* view) {
    SessionSet* const sessions = composer.sessions;
    if (sessions == nullptr || view == nil) {
        return nil;
    }
    const NSPoint point = windowFramebufferPoint(event, view);
    int paneIndex = -1;
    const bool offered = sessions->prepareContextMenu((int)(point.x), (int)(point.y), paneIndex);
    if (!offered) {
        return nil;
    }
    return [buildMenu(false, sessions->activeIndex(), paneIndex) autorelease];
}

namespace {
    // The well over the native title bar: the seam with its glow and
    // shade, the notch of the active tab filled with
    // the terminal's background, and the lip inside. Both views over
    // the title bar draw it whole and clip to their own frames, so the
    // strokes meet at their shared edge without a seam of their own.
    static void csdDrawWell(CsdTabsUi* owner, NSRect titlebar, NSAppearance* appearance) {
        const NSUInteger active = (NSUInteger)(owner->active);
        const NSRect bounds = titlebar;
        const TabLayout tabs = owner->layout(bounds.size.width);
        const WellStyle colors = owner->style(appearance);
        const CGFloat cellWidth = tabs.cellWidth;
        const CGFloat height = bounds.size.height;
        // The notch of the active tab, drawn from the seam up and back down
        // to it, y up: a flare out of the seam, two rounded top corners, a
        // flare back in.
        const CGFloat left = tabs.left + cellWidth * (CGFloat)(active);
        const CGFloat right = left + cellWidth;
        const CGFloat fillet = tabs.fillet;
        const CGFloat radius = tabs.radius;
        const CGFloat top = height - tabs.inset;
        NSBezierPath* const notch = [NSBezierPath bezierPath];
        [notch moveToPoint:NSMakePoint(left - fillet, 0)];
        [notch appendBezierPathWithArcWithCenter:NSMakePoint(left - fillet, fillet) radius:fillet startAngle:270 endAngle:360 clockwise:NO];
        [notch lineToPoint:NSMakePoint(left, top - radius)];
        [notch appendBezierPathWithArcWithCenter:NSMakePoint(left + radius, top - radius) radius:radius startAngle:180 endAngle:90 clockwise:YES];
        [notch lineToPoint:NSMakePoint(right - radius, top)];
        [notch appendBezierPathWithArcWithCenter:NSMakePoint(right - radius, top - radius) radius:radius startAngle:90 endAngle:0 clockwise:YES];
        [notch lineToPoint:NSMakePoint(right, fillet)];
        [notch appendBezierPathWithArcWithCenter:NSMakePoint(right + fillet, fillet) radius:fillet startAngle:180 endAngle:270 clockwise:NO];
        // The well outline: the seam along the whole bar, lifted into the
        // notch. Strokes centered on it leave their outer half on the
        // material; the fill covers the inner half.
        // The seam reaches both window edges in every window mode.
        const CGFloat width = bounds.size.width;
        NSBezierPath* const outline = [NSBezierPath bezierPath];
        [outline moveToPoint:NSMakePoint(0, 0)];
        [outline lineToPoint:NSMakePoint(left - fillet, 0)];
        [outline appendBezierPath:notch];
        [outline lineToPoint:NSMakePoint(width, 0)];
        outline.lineJoinStyle = NSLineJoinStyleRound;
        // The fill closes below the seam, through the content's top
        // point, so the notch continues straight into the terminal.
        NSBezierPath* const well = [[notch copy] autorelease];
        [well lineToPoint:NSMakePoint(right + fillet, -2)];
        [well lineToPoint:NSMakePoint(left - fillet, -2)];
        [well closePath];
        outline.lineWidth = 4;
        [colors.glow setStroke];
        [outline stroke];
        outline.lineWidth = 2;
        [colors.shade setStroke];
        [outline stroke];
        // The active tab is a piece of the terminal it fronts: its cell
        // wears the terminal's background and foreground. Idle tabs let
        // the native title bar show through.
        [colors.fill setFill];
        [well fill];
        [NSGraphicsContext saveGraphicsState];
        [well addClip];
        [colors.lip setStroke];
        [outline stroke];
        [NSGraphicsContext restoreGraphicsState];
        // The seam under the idle tabs, in the content's top point:
        // terminal background with the lip on it, from the window
        // edges to the active tab's flares.
        const CGFloat from = 0;
        const CGFloat to = width;
        const NSRect bands[2] = {
            NSMakeRect(from, -1, left - fillet > from ? left - fillet - from : 0, 1),
            NSMakeRect(right + fillet, -1, to > right + fillet ? to - right - fillet : 0, 1),
        };
        for (size_t at = 0; at < 2; ++at) {
            if (bands[at].size.width <= 0) {
                continue;
            }
            [colors.lip setFill];
            NSRectFill(bands[at]);
        }
    }
}

@implementation CsdTabBarView

- (BOOL)mouseDownCanMoveWindow {
    return NO;
}

- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    owner->redraw();
}

- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    // The seam strokes are centered on the view's bottom edge and the
    // well fill reaches below it. Since macOS 14 a view no longer clips
    // to its bounds by default, and the outer halves would land on the
    // terminal's top points as stray lines.
    NSRectClip(self.bounds);
    NSArray<NSString*>* const labels = owner->labels;
    const NSUInteger count = labels.count;
    if (count == 0) {
        return;
    }
    // Title bar coordinates, the seam at y = 0: this view starts at the
    // first tab and one point below the seam; the seam view covers the
    // gap before it.
    const CGFloat offset = self.frame.origin.x;
    const NSRect bounds = NSMakeRect(0, 0, self.frame.size.width + offset, self.bounds.size.height - 1);
    NSAffineTransform* const shift = [NSAffineTransform transform];
    [shift translateXBy:-offset yBy:1];
    [shift concat];
    csdDrawWell(owner, bounds, self.effectiveAppearance);
    const NSUInteger active = (NSUInteger)(owner->active);
    const TabLayout tabs = owner->layout(bounds.size.width);
    const CGFloat cellWidth = tabs.cellWidth;
    const CGFloat height = bounds.size.height;
    const Color terminalForeground = owner->composer.opts->vt.fg;
    NSColor* const activeText = csdColor(terminalForeground, 1.0);
    NSColor* const activeGlyphs = [activeText colorWithAlphaComponent:0.75];
    // The strip is our own surface, and the system label tiers are tuned
    // for controls on the standard material: tertiary label over a dark
    // title bar measures 1.16:1 against it (issue 84), which is nothing.
    // Every idle tier moves one step up, and the hairlines are mixed from
    // the label color so they keep following the appearance.
    // Idle tiers derive from the theme foreground: labelColor resolves
    // through the effective appearance, which in this chrome can lag
    // the window's and render idle tabs near-invisible.
    NSColor* const idleText = csdColor(terminalForeground, 0.58);
    NSColor* const idleGlyphs = csdColor(terminalForeground, 0.42);
    NSColor* const hairline = [NSColor.labelColor colorWithAlphaComponent:0.4];
    NSMutableParagraphStyle* const centered = [[[NSMutableParagraphStyle alloc] init] autorelease];
    centered.alignment = NSTextAlignmentCenter;
    // Long shell titles differ at the tail; keep it, iTerm style.
    centered.lineBreakMode = NSLineBreakByTruncatingHead;
    NSFont* const activeFont = [NSFont titleBarFontOfSize:0];
    NSFont* const idleFont = [NSFont systemFontOfSize:activeFont.pointSize];
    NSDictionary* const activeAttributes = @{
        NSFontAttributeName : activeFont,
        NSForegroundColorAttributeName : activeText,
        NSParagraphStyleAttributeName : centered,
    };
    NSDictionary* const idleAttributes = @{
        NSFontAttributeName : idleFont,
        NSForegroundColorAttributeName : idleText,
        NSParagraphStyleAttributeName : centered,
    };
    NSDictionary* const activeGlyphAttributes = @{
        NSFontAttributeName : activeFont,
        NSForegroundColorAttributeName : activeGlyphs,
    };
    NSDictionary* const idleGlyphAttributes = @{
        NSFontAttributeName : idleFont,
        NSForegroundColorAttributeName : idleGlyphs,
    };
    const auto drawGlyph = [&](NSString* glyph, CGFloat x, NSDictionary* attributes) {
        const NSSize size = [glyph sizeWithAttributes:attributes];
        [glyph drawAtPoint:NSMakePoint(x, bounds.origin.y + (height - size.height) / 2) withAttributes:attributes];
    };
    for (NSUInteger at = 0; at < count; ++at) {
        const NSRect cell = NSMakeRect(tabs.left + cellWidth * (CGFloat)(at), bounds.origin.y, cellWidth, height);
        // Hairlines separate bare cells only; the well draws its own
        // edges. The leftmost tab has the drag gap to its left, and that
        // seam wants the same line unless the tab itself is the well.
        if (at != active && (at == 0 || at - 1 != active)) {
            [hairline setFill];
            NSRectFillUsingOperation(NSMakeRect(cell.origin.x, cell.origin.y + 7, 1, height - 14), NSCompositingOperationSourceOver);
        }
        NSDictionary* const glyphAttributes = at == active ? activeGlyphAttributes : idleGlyphAttributes;
        if (showsCloseButton(cellWidth)) {
            drawGlyph(@"×", cell.origin.x + 9, glyphAttributes);
        }
        CGFloat trailing = 8;
        if (at < 9 && cellWidth >= 96) {
            NSString* const hint = [NSString stringWithFormat:@"⌘%u", (unsigned)(at + 1)];
            const NSSize hintSize = [hint sizeWithAttributes:glyphAttributes];
            trailing += hintSize.width + 8;
            drawGlyph(hint, NSMaxX(cell) - 8 - hintSize.width, glyphAttributes);
        }
        NSDictionary* const attributes = at == active ? activeAttributes : idleAttributes;
        NSString* const label = labels[at];
        const NSSize size = [label sizeWithAttributes:attributes];
        const CGFloat leading = showsCloseButton(cellWidth) ? csdTabCloseZone : 2;
        const CGFloat available = cell.size.width - leading - trailing;
        if (available <= 0) {
            continue;
        }
        const NSRect text = NSMakeRect(cell.origin.x + leading, cell.origin.y + (height - size.height) / 2, available, size.height);
        [label drawInRect:text withAttributes:attributes];
    }
    // The trailing new-tab cell: bare material, a plus, and a hairline
    // against the last tab unless the well already draws that edge.
    const CGFloat plusLeft = tabs.left + tabs.tabsWidth;
    if (count - 1 != active) {
        [hairline setFill];
        NSRectFillUsingOperation(NSMakeRect(plusLeft, bounds.origin.y + 7, 1, height - 14), NSCompositingOperationSourceOver);
    }
    NSString* const plus = @"+";
    const NSSize plusSize = [plus sizeWithAttributes:idleGlyphAttributes];
    drawGlyph(plus, plusLeft + (csdTabPlusWidth - plusSize.width) / 2, idleGlyphAttributes);
}

- (void)rightMouseDown:(NSEvent*)event {
    const NSUInteger count = owner->labels.count;
    if (count == 0) {
        return;
    }
    const NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    const TabLayout tabs = owner->layout(self.frame.size.width + self.frame.origin.x);
    const CGFloat x = point.x;
    if (x < 0) {
        return;
    }
    // The trailing cell past the last tab is the new-tab cell; its menu
    // offers only the action its click performs.
    NSUInteger index = count;
    if (x < tabs.tabsWidth) {
        index = (NSUInteger)(x / tabs.cellWidth);
        if (index >= count) {
            index = count - 1;
        }
    }
    NSMenu* const menu = owner->buildMenu(true, (size_t)(index), -1);
    [menu autorelease];
    [NSMenu popUpContextMenu:menu withEvent:event forView:self];
}

- (void)mouseDown:(NSEvent*)event {
    const NSUInteger count = owner->labels.count;
    if (count == 0) {
        return;
    }
    const NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    const TabLayout tabs = owner->layout(self.frame.size.width + self.frame.origin.x);
    // Local x runs from the first tab.
    const CGFloat x = point.x;
    if (x < 0) {
        return;
    }
    if (x >= tabs.tabsWidth) {
        owner->tabOpened();
        return;
    }
    NSUInteger index = (NSUInteger)(x / tabs.cellWidth);
    if (index >= count) {
        index = count - 1;
    }
    if (showsCloseButton(tabs.cellWidth) && x - tabs.cellWidth * (CGFloat)(index) < csdTabCloseZone) {
        owner->tabClosed((size_t)(index));
        return;
    }
    if (event.clickCount >= 2) {
        owner->beginRename((size_t)(index), self);
        return;
    }
    owner->tabSelected((size_t)(index));
}

@end

// macOS can clear keyWindow while the menu is tracking. Panels are
// excluded from orderedWindows, so do not fall through to the terminal.
static NSWindow* menuWindow() {
    if (NSApp.keyWindow) {
        return NSApp.keyWindow;
    }
    for (NSWindow* window in NSApp.windows) {
        if (window.visible && [window isKindOfClass:NSPanel.class] && window.canBecomeKeyWindow) {
            return window;
        }
    }
    return NSApp.mainWindow;
}

@implementation PaneMenuActionTarget

- (void)activate:(id)sender {
    const int tag = (int)[sender tag];
    NSWindow* key = menuWindow();
    if (tag == closeCurrent && key != owner->nativeWindow()) {
        [key performClose:sender];
        return;
    }
    if ((tag == copyText || tag == pasteText) &&
        (key != owner->nativeWindow() || [key.firstResponder isKindOfClass:NSText.class])) {
        [NSApp sendAction:tag == copyText ? @selector(copy:) : @selector(paste:) to:nil from:sender];
        return;
    }
    size_t index = (size_t)(-1);
    if (tabId) {
        SessionSet* sessions = owner->composer.sessions;
        if (!sessions || (index = sessions->indexForTab(tabId)) == sessions->count()) {
            return;
        }
    }
    if (paneId) {
        SessionSet* sessions = owner->composer.sessions;
        VisiblePane pane{};
        if (!sessions || index != sessions->activeIndex() ||
            !sessions->focusedVisiblePane(pane) || pane.id != paneId ||
            (tag == paneMenuClosePane && sessions->visiblePaneCount() < 2)) {
            return;
        }
    }
    owner->paneMenuAction(tag, index);
}

- (BOOL)validateMenuItem:(NSMenuItem*)item {
    if (tabId) {
        return item.enabled;
    }
    SessionSet* sessions = owner->composer.sessions;
    const NSInteger tag = item.tag;
    if (tag == paneMenuEditConfig || tag == closeCurrent) {
        return YES;
    }
    NSWindow* key = menuWindow();
    if (key && key != owner->nativeWindow() && tag != copyText && tag != pasteText) {
        return NO;
    }
    if (!sessions) {
        return NO;
    }
    if (tag == previousTab || tag == nextTab) {
        return sessions->count() > 1;
    }
    if (tag == previousPane || tag == nextPane || tag == paneMenuClosePane) {
        return sessions->visiblePaneCount() > 1;
    }
    return YES;
}

@end

@implementation TabRenameTarget

- (BOOL)control:(NSControl*)control textView:(NSTextView*)textView doCommandBySelector:(SEL)commandSelector {
    (void)textView;
    if (commandSelector == @selector(cancelOperation:)) {
        owner->endRename(false);
        return YES;
    }
    if (commandSelector == @selector(insertNewline:)) {
        // Ending editing runs controlTextDidEndEditing, which commits.
        NSWindow* const window = control.window;
        [window makeFirstResponder:window.contentView];
        return YES;
    }
    return NO;
}

- (void)controlTextDidBeginEditing:(NSNotification*)notification {
    if (owner == nil) {
        return;
    }
    NSTextField* const field = (NSTextField*)(notification.object);
    NSWindow* const window = field.window;
    if (window == nil) {
        return;
    }
    id const editor = [window fieldEditor:YES forObject:field];
    if (![editor isKindOfClass:[NSTextView class]]) {
        return;
    }
    // The caret and the inverted selection come from the config too:
    // AppKit's accent blue belongs to the OS, not to this theme.
    NSTextView* const textView = (NSTextView*)(editor);
    textView.insertionPointColor = csdColor(owner->composer.opts->vt.fg, 1.0);
    textView.selectedTextAttributes = @{
        NSForegroundColorAttributeName : csdColor(owner->composer.opts->vt.bg, 1.0),
        NSBackgroundColorAttributeName : csdColor(owner->composer.opts->vt.fg, 1.0),
    };
}

- (void)controlTextDidEndEditing:(NSNotification*)notification {
    (void)notification;
    owner->endRename(true);
}

@end

@implementation CsdSeamView

- (BOOL)mouseDownCanMoveWindow {
    return YES;
}

- (NSView*)hitTest:(NSPoint)point {
    (void)point;
    return nil;
}

- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    NSRectClip(self.bounds);
    if (owner->labels.count == 0) {
        return;
    }
    const NSRect titlebar = NSMakeRect(0, 0, self.superview.bounds.size.width, self.bounds.size.height - 1);
    NSAffineTransform* const shift = [NSAffineTransform transform];
    [shift translateXBy:0 yBy:1];
    [shift concat];
    csdDrawWell(owner, titlebar, self.effectiveAppearance);
}

@end

@implementation TabStripView

- (BOOL)isFlipped {
    return YES;
}

- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    NSRectClip(self.bounds);
    const NSRect bounds = self.bounds;
    const TabPosition position = owner->composer.opts->tabPosition;
    const bool vertical = position == TabPosition::Left || position == TabPosition::Right;
    const WellStyle style = owner->style(self.effectiveAppearance);
    const Color bg = owner->composer.opts->vt.bg;
    const bool dark = csdDarkAppearance(self.effectiveAppearance);
    // The strip body sits a step below the terminal's own background;
    // the active tab's cell fills with that background, like the well.
    [csdMix(bg.red / 255.0, bg.green / 255.0, bg.blue / 255.0, 0, 0, 0, dark ? 0.22 : 0.08) setFill];
    NSRectFill(bounds);
    NSArray<NSString*>* const labels = owner->labels;
    const NSUInteger count = labels.count;
    const NSUInteger active = (NSUInteger)(owner->active);
    NSFont* const activeFont = [NSFont titleBarFontOfSize:0];
    NSFont* const idleFont = [NSFont systemFontOfSize:activeFont.pointSize];
    const Color terminalForeground = owner->composer.opts->vt.fg;
    NSDictionary* const activeAttributes = @{
        NSFontAttributeName : activeFont,
        NSForegroundColorAttributeName : csdColor(terminalForeground, 1.0),
    };
    // Idle tiers derive from the theme foreground, not labelColor: the
    // strip sits in the layer-backed content view, whose effective
    // appearance does not reliably follow the window's, and black-on-
    // black idle labels were the result.
    NSDictionary* const idleAttributes = @{
        NSFontAttributeName : idleFont,
        NSForegroundColorAttributeName : csdColor(terminalForeground, 0.62),
    };
    const auto drawGlyph = [&](NSString* glyph, CGFloat x, CGFloat centerY, NSDictionary* attributes) {
        const NSSize size = [glyph sizeWithAttributes:attributes];
        [glyph drawAtPoint:NSMakePoint(x, centerY - size.height / 2) withAttributes:attributes];
    };
    for (NSUInteger at = 0; at < count; ++at) {
        const NSRect cell = owner->stripCellRect(at, bounds, count);
        const bool isActive = at == active;
        if (isActive) {
            [style.fill setFill];
            NSRectFill(cell);
        }
        NSDictionary* const attributes = isActive ? activeAttributes : idleAttributes;
        const CGFloat midY = cell.origin.y + cell.size.height / 2;
        if (vertical) {
            const NSSize glyphSize = [@"\u00d7" sizeWithAttributes:attributes];
            drawGlyph(@"\u00d7", NSMaxX(cell) - 12 - glyphSize.width, midY, attributes);
        } else if (showsCloseButton(NSWidth(cell))) {
            drawGlyph(@"\u00d7", cell.origin.x + 9, midY, attributes);
        }
        NSString* const label = labels[at];
        const NSSize size = [label sizeWithAttributes:attributes];
        CGFloat trailing = 8;
        if (!vertical && at < 9 && NSWidth(cell) >= 96) {
            NSString* const hint = [NSString stringWithFormat:@"\u2318%u", (unsigned)(at + 1)];
            const NSSize hintSize = [hint sizeWithAttributes:attributes];
            trailing += hintSize.width + 8;
            drawGlyph(hint, NSMaxX(cell) - 8 - hintSize.width, midY, attributes);
        }
        const CGFloat leading = showsCloseButton(NSWidth(cell)) ? csdTabCloseZone : 2;
        const CGFloat textX = cell.origin.x + (vertical ? 10 : leading);
        const CGFloat textWidth = vertical ? cell.size.width - 38 : cell.size.width - leading - trailing;
        if (textWidth > 0) {
            NSMutableParagraphStyle* const paragraph = [[[NSMutableParagraphStyle alloc] init] autorelease];
            paragraph.lineBreakMode = NSLineBreakByTruncatingHead;
            NSMutableDictionary* const labelAttributes = [attributes mutableCopy];
            [labelAttributes setObject:paragraph forKey:NSParagraphStyleAttributeName];
            [NSGraphicsContext saveGraphicsState];
            NSRectClip(cell);
            const NSRect text = NSMakeRect(textX, midY - size.height / 2, textWidth, size.height);
            [label drawInRect:text withAttributes:labelAttributes];
            [NSGraphicsContext restoreGraphicsState];
            [labelAttributes release];
        }
        // Hairlines between idle cells, like the title-bar strip.
        if (at + 1 < count && at != active && at + 1 != active) {
            [style.lip setFill];
            if (vertical) {
                NSRectFillUsingOperation(NSMakeRect(cell.origin.x + 10, NSMaxY(cell) - 1, cell.size.width - 20, 1), NSCompositingOperationSourceOver);
            } else {
                NSRectFillUsingOperation(NSMakeRect(NSMaxX(cell) - 1, cell.origin.y + 7, 1, cell.size.height - 14), NSCompositingOperationSourceOver);
            }
        }
    }
    [style.lip setFill];
    if (vertical) {
        // The inner edge against the terminal grid.
        const CGFloat x = position == TabPosition::Left ? NSMaxX(bounds) - 1 : bounds.origin.x;
        NSRectFillUsingOperation(NSMakeRect(x, bounds.origin.y, 1, bounds.size.height), NSCompositingOperationSourceOver);
    } else {
        NSRectFillUsingOperation(NSMakeRect(bounds.origin.x, bounds.origin.y, bounds.size.width, 1), NSCompositingOperationSourceOver);
    }
    const NSRect plus = owner->stripPlusRect(bounds, count);
    if (plus.size.width > 0 && plus.size.height > 0) {
        const NSString* const glyph = @"+";
        const NSSize size = [glyph sizeWithAttributes:idleAttributes];
        [glyph drawAtPoint:NSMakePoint(plus.origin.x + (plus.size.width - size.width) / 2, plus.origin.y + (plus.size.height - size.height) / 2) withAttributes:idleAttributes];
    }
}

- (void)mouseDown:(NSEvent*)event {
    const NSUInteger count = owner->labels.count;
    if (count == 0) {
        return;
    }
    const NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    const int hit = owner->stripHit(point, self.bounds, count);
    if (hit == -1) {
        owner->tabOpened();
        return;
    }
    if (hit < 0) {
        return;
    }
    const NSRect cell = owner->stripCellRect((size_t)(hit), self.bounds, count);
    if (owner->stripCloseHit(point, cell)) {
        owner->tabClosed((size_t)(hit));
        return;
    }
    if (event.clickCount >= 2) {
        owner->beginRename((size_t)(hit), self);
        return;
    }
    owner->tabSelected((size_t)(hit));
}

- (void)rightMouseDown:(NSEvent*)event {
    const NSUInteger count = owner->labels.count;
    if (count == 0) {
        return;
    }
    const NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    const int hit = owner->stripHit(point, self.bounds, count);
    if (hit < -1) {
        return;
    }
    const NSUInteger index = hit == -1 ? count : (NSUInteger)(hit);
    NSMenu* const menu = owner->buildMenu(true, (size_t)(index), -1);
    [menu autorelease];
    [NSMenu popUpContextMenu:menu withEvent:event forView:self];
}

@end

// The platform content view's right-button hook, installed at runtime
// in apply(). PltView overrides rightMouseDown: without calling super,
// so AppKit never consults menuForEvent: on it - intercepting the
// override itself is the only reliable place to claim the press.
// The original implementations are kept and run whenever the chrome
// does not claim the gesture (mouse-tracking applications, Shift
// held, no owner yet), so terminal delivery is unchanged. Presenting
// from the real event keeps the menu off any synthesized-event path.
namespace {
    static IMP shittyOrigRightMouseDown = nil;
    static IMP shittyOrigRightMouseUp = nil;

    static void shittyRightMouseDown(id self, SEL _cmd, NSEvent* event) {
        CsdTabsUi* const owner = (CsdTabsUi*)objc_getAssociatedObject(self, &csdContextMenuOwnerKey);
        NSMenu* menu = nil;
        if (owner != nil && (event.modifierFlags & NSEventModifierFlagShift) == 0) {
            menu = owner->paneMenuForEvent(event, (NSView*)(self));
        }
        if (owner != nil && owner->composer.opts->vt.verbose) {
            fprintf(stderr, "%s: tabs: screen right-click claimed=%d shift=%d\n", owner->composer.brand->identifierCString(), menu != nil ? 1 : 0, (event.modifierFlags & NSEventModifierFlagShift) != 0 ? 1 : 0);
        }
        if (menu != nil) {
            owner->screenMenuSwallowed = true;
            [NSMenu popUpContextMenu:menu withEvent:event forView:(NSView*)(self)];
            owner->screenMenuSwallowed = false;
            return;
        }
        if (shittyOrigRightMouseDown != nil) {
            ((void (*)(id, SEL, NSEvent*))(shittyOrigRightMouseDown))(self, _cmd, event);
        }
    }

    static void shittyRightMouseUp(id self, SEL _cmd, NSEvent* event) {
        CsdTabsUi* const owner = (CsdTabsUi*)objc_getAssociatedObject(self, &csdContextMenuOwnerKey);
        if (owner != nil && owner->screenMenuSwallowed) {
            owner->screenMenuSwallowed = false;
            return;
        }
        if (shittyOrigRightMouseUp != nil) {
            ((void (*)(id, SEL, NSEvent*))(shittyOrigRightMouseUp))(self, _cmd, event);
        }
    }

    static void shittyInstallPltMenuHook() {
        static bool installed = false;
        if (installed) {
            return;
        }
        installed = true;
        Class const pltView = objc_getClass("PltView");
        if (pltView == nil) {
            return;
        }
        Method const down = class_getInstanceMethod(pltView, @selector(rightMouseDown:));
        if (down != nil) {
            shittyOrigRightMouseDown = method_getImplementation(down);
            class_replaceMethod(pltView, @selector(rightMouseDown:), (IMP)(shittyRightMouseDown), method_getTypeEncoding(down));
        }
        Method const up = class_getInstanceMethod(pltView, @selector(rightMouseUp:));
        if (up != nil) {
            shittyOrigRightMouseUp = method_getImplementation(up);
            class_replaceMethod(pltView, @selector(rightMouseUp:), (IMP)(shittyRightMouseUp), method_getTypeEncoding(up));
        }
    }
}

void CsdTabsUi::installContextMenuHook() {
    shittyInstallPltMenuHook();
}

void createWindowUi(ObjPool& owner, Composer& composer) {
    if (composer.window && composer.window->renderContext().backend == plt::RenderBackend::Cocoa) {
        composer.windowUi = owner.make<CsdTabsUi>(composer);
    }
}
