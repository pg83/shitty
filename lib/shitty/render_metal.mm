/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include "render_metal.h"

#include "brand.h"
#include "render.h"
#include "options.h"
#include "composer.h"
#include "font_pack.h"
#include "render_msl.h"
#include "span_shaper.h"
#include "pane_dividers.h"

#include <lib/vterm/vterm.h>
#include <lib/vterm/screen.h>
#include <lib/vterm/listener.h>
#include <lib/vterm/cell_extra_store.h>

#include <std/ios/sys.h>
#include <std/sys/crt.h>
#include <std/alg/minmax.h>
#include <std/dbg/assert.h>
#include <std/lib/buffer.h>
#include <std/lib/vector.h>
#include <std/sys/atomic.h>
#include <std/mem/obj_pool.h>

#include <plt/window.h>

#define Point MacLegacyPoint
#define Rect MacLegacyRect

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>

#undef Rect
#undef Point

#include <sched.h>
#include <stdio.h>

using namespace stl;

namespace {
    static constexpr u32 gpuBold = 1u << 2;
    static constexpr u32 gpuItalic = 1u << 3;
    static constexpr u32 gpuUnderline = 1u << 4;
    static constexpr u32 gpuInverse = 1u << 5;
    static constexpr u32 gpuWrap = 1u << 6;
    static constexpr u32 gpuFaint = 1u << 8;
    static constexpr u32 gpuBlink = 1u << 9;
    static constexpr u32 gpuConceal = 1u << 10;
    static constexpr u32 gpuStrike = 1u << 11;
    static constexpr u32 gpuOverline = 1u << 12;
    static constexpr u32 gpuUnderlineStyle = 0x7u << 13;
    static constexpr u32 gpuDoubleWidth = 1u << 16;
    static constexpr u32 gpuDoubleWidthContinuation = 1u << 17;
    static constexpr u32 gpuProtection = 0x3u << 18;
    static constexpr u32 gpuDrawn = 1u << 20;
    static constexpr u32 framesInFlight = 3;

    // strip: the pixel offset of the cell's slice base in its plane's
    // arena, the top bit selecting the color plane; stripNone marks a
    // cell with no strip (blank, or coverage the shader synthesizes).
    static constexpr u32 stripNone = 0xffffffffu;
    static constexpr u32 stripColorPlane = 0x80000000u;

    struct GpuCell {
        u32 codepoint = ' ';
        u32 attributes = 0;
        u32 foreground = 0;
        u32 background = 0;
        u32 underlineColor = 0;
        u32 hyperlink = 0;
        u32 strip = stripNone;
        u32 stripStride = 0;
        u32 semantic = 0;
        u32 lineAttribute = 0;
    };

    static_assert(sizeof(GpuCell) == 40, "Metal cell layout mismatch");

    struct GpuCellUpdate {
        u32 sourceIndex;
        u32 outputIndex;
        GpuCell cell;
    };

    static_assert(sizeof(GpuCellUpdate) == 48, "Metal cell update layout mismatch");

    struct PushConstants {
        u32 glyphWidth;
        u32 glyphHeight;
        float boxDrawingStroke;
        u32 columns;
        u32 rows;
        u32 outputWidth;
        u32 outputHeight;
        u32 originX;
        u32 originY;
        u32 cursorColor;
        i32 cursorX;
        i32 cursorY;
        u32 cursorStyle;
        u32 screenReverseVideo;
        i32 selectionLeft;
        i32 selectionTop;
        i32 selectionRight;
        i32 selectionBottom;
        u32 rectangularSelection;
        u32 showWraps;
        u32 selectionForeground;
        u32 selectionBackground;
        u32 selectionColorMask;
        u32 blinkVisible;
        u32 cursorBlink;
        u32 hoveredHyperlink;
        u32 hoveredLinkBegin;
        u32 hoveredLinkEnd;
        u32 updateCount;
        u32 cursorKeepSelectionFg;
        // The focused pane's column range in window cells, left in the low
        // half and right (exclusive) in the high half: a linear selection
        // run must stop at the divider, not run across the sibling pane.
        u32 paneColumns;
    };

    static_assert(sizeof(PushConstants) == 124, "Metal push constant layout mismatch");

    struct PresentationState {
        TerminalCursor cursor;
        Rect selection;
        // The focused pane's rectangle in window cells, captured with the
        // selection so the shader can bound the run to its own pane.
        u32 paneColumns = 0;
        Color selectionForeground;
        Color selectionBackground;
        u8 selectionColorMask = 0;
        u32 hoveredHyperlink = 0;
        u32 hoveredLinkBegin = 0;
        u32 hoveredLinkEnd = 0;
        bool screenReverse = false;
        bool blinkVisible = true;
        bool cursorBlink = false;
    };

    struct PresentationFrame {
        id<MTLCommandBuffer> commandBuffer = nil;
        // Per-frame: draw() waits only this frame's fence, so a shared
        // update buffer would be rewritten while older frames still read
        // it on the GPU.
        id<MTLBuffer> cellBuffer = nil;
        size_t cellCapacity = 0;
    };

    struct MetalRendererImpl;

    struct CallMetalFontChanged final: public Listener {
        explicit CallMetalFontChanged(MetalRendererImpl* renderer);

        void onListen(void*) override;

        MetalRendererImpl* renderer;
    };

    struct MetalRendererImpl final: public Renderer {
        MetalRendererImpl(Composer& composer, CAMetalLayer* layer);
        ~MetalRendererImpl();

        bool initialize();
        bool update(const TerminalUpdate& update) override;
        bool updatePanes(const PaneFrame* frames, size_t count) override;
        bool updatePanesOnce(const PaneFrame* frames, size_t count);
        bool repaint() override;

        void resetFontResources();
        void materializeCells(const TerminalCell* input, GpuCell* output, u16 count, u8 lineAttribute, const TerminalColors& colors);
        bool ensureArenaBuffer(id<MTLBuffer>& buffer, size_t& capacity, size_t& uploaded, size_t needed);
        bool uploadArenas(SpanShaper& shaper, u32 generation);
        void applySpanStrips(u32 rowIndex, const ScreenRowSpan& span, u16 columns);
        void assignRowStrips(Screen& shapes, SpanShaper& shaper, u16 row, const PaneFrame& frame);
        void overrideOverlayStrips(SpanShaper& shaper, const TerminalUpdate& update, const PaneFrame& frame);
        u32 assignStrips(const TerminalUpdate& update, const PaneFrame& frame);
        void fillSeparators(const PaneFrame* frames, size_t count);
        const PaneFrame* paneAt(u16 column, u16 row) const;
        bool ensureTargets(u32 width, u32 height);
        bool ensureCellBuffer(PresentationFrame& frame, size_t count);
        u32 buildCellUpdates(PresentationFrame& frame);
        bool draw();
        void waitFrames();
        void destroyTargets();
        void destroyFontResources();
        void capture(const TerminalUpdate& update, const PaneFrame& frame);
        static u32 packColor(Color color);

        Composer& composer;
        CAMetalLayer* metalLayer;
        id<MTLDevice> device = nil;
        id<MTLCommandQueue> queue = nil;
        id<MTLComputePipelineState> pipeline = nil;
        // The strip arenas mirrored on the device; append-only between
        // collections, so only the tail copies each frame.
        id<MTLBuffer> maskArena = nil;
        id<MTLBuffer> colorArena = nil;
        size_t maskArenaCapacity = 0;
        size_t colorArenaCapacity = 0;
        size_t maskArenaUploaded = 0;
        size_t colorArenaUploaded = 0;
        // The arena generation the device copies mirror; a mismatch means
        // the strips moved wholesale and everything re-uploads.
        u32 stripGeneration = 0;
        Color clearBackground = composer.opts->vt.bg;
        Color clearForeground = composer.opts->vt.fg;
        Color clearPalette8 = composer.opts->vt.fg;
        PresentationFrame frames[framesInFlight];
        u32 currentFrame = 0;
        u32 outputWidth = 0;
        u32 outputHeight = 0;
        Vector<GpuCell> cells;
        Vector<u8> paneIdentityScratch;
        Vector<ScreenRowSpan> spanScratch;
        // The rects of the frame being presented, kept for the
        // double-size line mapping in buildCellUpdates().
        Vector<PaneFrame> frameRects;
        bool structureValid = false;
        u16 cellColumns = 0;
        u16 cellRows = 0;
        PresentationState state;
        // Presents in flight through the async path; draw() skips
        // instead of blocking in nextDrawable when the drawables are
        // busy, and teardown drains this before releasing anything a
        // completion handler touches.
        u32 inflightPresents = 0;
        bool transactionalPresent = true;
        bool stateValid = false;
        bool ready = false;
    };
}

CallMetalFontChanged::CallMetalFontChanged(MetalRendererImpl* renderer_)
    : renderer(renderer_)
{
}

void CallMetalFontChanged::onListen(void*) {
    renderer->resetFontResources();
}

MetalRendererImpl::MetalRendererImpl(Composer& composer_, CAMetalLayer* layer_)
    : composer(composer_)
    , metalLayer([layer_ retain])
{
}

MetalRendererImpl::~MetalRendererImpl() {
    waitFrames();
    destroyTargets();
    destroyFontResources();
    for (PresentationFrame& frame : frames) {
        [frame.cellBuffer release];
        frame.cellBuffer = nil;
        frame.cellCapacity = 0;
    }
    [pipeline release];
    [queue release];
    [device release];
    [metalLayer release];
}

bool MetalRendererImpl::initialize() {
    device = MTLCreateSystemDefaultDevice();
    if (device == nil) {
        return false;
    }
    queue = [device newCommandQueue];
    if (queue == nil) {
        return false;
    }
    NSString* const source = [[NSString alloc] initWithBytes:renderMetalSource length:sizeof(renderMetalSource) - 1 encoding:NSUTF8StringEncoding];
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    [source release];
    if (library == nil) {
        if (error != nil) {
            sysE << StringView(u8"Metal shader compilation failed: ") << StringView(error.localizedDescription.UTF8String) << endL;
        }
        return false;
    }
    id<MTLFunction> function = [library newFunctionWithName:@"main0"];
    if (function != nil) {
        pipeline = [device newComputePipelineStateWithFunction:function error:&error];
    }
    [function release];
    [library release];
    if (pipeline == nil) {
        if (error != nil) {
            sysE << StringView(u8"Metal pipeline creation failed: ") << StringView(error.localizedDescription.UTF8String) << endL;
        }
        return false;
    }

    // The shader dereferences both arenas unconditionally; give them
    // valid storage before the first strips arrive.
    if (!ensureArenaBuffer(maskArena, maskArenaCapacity, maskArenaUploaded, 4) || !ensureArenaBuffer(colorArena, colorArenaCapacity, colorArenaUploaded, 4)) {
        return false;
    }

    // The compute shader writes cell pixels straight into the drawable, so the
    // layer must not be framebuffer-only. presentsWithTransaction starts on:
    // draw() keeps it on only during live resize, where a drawable must
    // present inside the same CoreAnimation transaction as the bounds change
    // (no resize flicker), and turns it off everywhere else for asynchronous
    // presents. allowsNextDrawableTimeout=NO makes nextDrawable block for a
    // free drawable instead of returning nil; the in-flight gate in draw()
    // keeps that wait short.
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    metalLayer.device = device;
    metalLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    metalLayer.framebufferOnly = NO;
    metalLayer.presentsWithTransaction = YES;
    metalLayer.maximumDrawableCount = framesInFlight;
    metalLayer.allowsNextDrawableTimeout = NO;
    metalLayer.contentsGravity = kCAGravityTopLeft;
    metalLayer.magnificationFilter = kCAFilterNearest;
    metalLayer.minificationFilter = kCAFilterNearest;
    // The shader writes sRGB-encoded bytes into an _Unorm drawable; tag the
    // layer sRGB so the compositor reads them as sRGB (matches the previous
    // IOSurface colour-space tagging).
    CGColorSpaceRef colorSpace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (colorSpace != nullptr) {
        metalLayer.colorspace = colorSpace;
        CGColorSpaceRelease(colorSpace);
    }
    [CATransaction commit];

    ready = true;
    return ready;
}

void MetalRendererImpl::destroyFontResources() {
    [maskArena release];
    [colorArena release];
    maskArena = nil;
    colorArena = nil;
    maskArenaCapacity = 0;
    colorArenaCapacity = 0;
    maskArenaUploaded = 0;
    colorArenaUploaded = 0;
}

void MetalRendererImpl::resetFontResources() {
    waitFrames();
    // The screen reset its arenas with the font; generation zero never
    // occurs there, so everything re-uploads on the next frame.
    maskArenaUploaded = 0;
    colorArenaUploaded = 0;
    stripGeneration = 0;
    cells.clear();
    cellColumns = 0;
    cellRows = 0;
    stateValid = false;
    structureValid = false;
}

bool MetalRendererImpl::ensureArenaBuffer(id<MTLBuffer>& buffer, size_t& capacity, size_t& uploaded, size_t needed) {
    if (needed < 4) {
        needed = 4;
    }
    if (buffer != nil && capacity >= needed) {
        return true;
    }
    size_t next = capacity < 4096 ? 4096 : capacity;
    while (next < needed) {
        next *= 2;
    }
    // Growth is rare (font or viewport change); a drain keeps the swap
    // trivially safe against frames in flight.
    waitFrames();
    [buffer release];
    buffer = [device newBufferWithLength:next options:MTLResourceStorageModeShared];
    if (buffer == nil) {
        capacity = 0;
        uploaded = 0;
        return false;
    }
    capacity = next;
    uploaded = 0;
    return true;
}

bool MetalRendererImpl::uploadArenas(SpanShaper& shaper, u32 generation) {
    const size_t maskUsed = shaper.spanMaskUsed();
    const size_t colorUsed = shaper.spanColorUsed() * sizeof(u32);
    if (generation != stripGeneration) {
        // The strips moved wholesale (collection or font change): the
        // device copies restart from the beginning, which rewrites bytes
        // an in-flight frame may still read.
        waitFrames();
        maskArenaUploaded = 0;
        colorArenaUploaded = 0;
    }
    if (!ensureArenaBuffer(maskArena, maskArenaCapacity, maskArenaUploaded, maskUsed) || !ensureArenaBuffer(colorArena, colorArenaCapacity, colorArenaUploaded, colorUsed)) {
        return false;
    }
    if (maskUsed > maskArenaUploaded) {
        // The tail lands beyond anything an in-flight frame reads.
        memcpy((u8*)(maskArena.contents) + maskArenaUploaded, shaper.spanMask() + maskArenaUploaded, maskUsed - maskArenaUploaded);
        maskArenaUploaded = maskUsed;
    }
    if (colorUsed > colorArenaUploaded) {
        memcpy((u8*)(colorArena.contents) + colorArenaUploaded, (const u8*)(shaper.spanColor()) + colorArenaUploaded, colorUsed - colorArenaUploaded);
        colorArenaUploaded = colorUsed;
    }
    stripGeneration = generation;
    return true;
}

void MetalRendererImpl::applySpanStrips(u32 rowIndex, const ScreenRowSpan& span, u16 columns) {
    if (span.missing || span.end <= span.begin || span.end > columns) {
        return;
    }
    const u32 stride = (u32)(span.end - span.begin) * composer.geometry.cellPixelWidth;
    for (u16 column = span.begin; column < span.end; ++column) {
        GpuCell& cell = cells.mut(rowIndex + column);
        cell.strip = (span.offset + (u32)(column - span.begin) * composer.geometry.cellPixelWidth) | (span.color ? stripColorPlane : 0);
        cell.stripStride = stride;
    }
}

void MetalRendererImpl::assignRowStrips(Screen& shapes, SpanShaper& shaper, u16 row, const PaneFrame& frame) {
    const u32 rowIndex = ((u32)(frame.cellY) + (u32)(row)) * cellColumns + frame.cellX;
    GpuCell* const rowCells = cells.mutData() + rowIndex;
    for (u16 column = 0; column < frame.columns; ++column) {
        rowCells[column].strip = stripNone;
        rowCells[column].stripStride = 0;
    }
    const ScreenRowRef rowRef = shapes.viewRow(row);
    const size_t count = shaper.rowSpans(rowRef.cells, frame.columns, rowRef.id, spanScratch.mutData());
    for (size_t index = 0; index < count; ++index) {
        applySpanStrips(rowIndex, spanScratch[index], frame.columns);
    }
}

void MetalRendererImpl::overrideOverlayStrips(SpanShaper& shaper, const TerminalUpdate& update, const PaneFrame& frame) {
    if (update.overlayCount == 0) {
        return;
    }
    // The preedit preview covers the underlying strips wholesale: its
    // blank cells hide the text below them.
    const u32 rowIndex = ((u32)(frame.cellY) + (u32)(update.overlayRow)) * cellColumns + frame.cellX;
    for (u32 index = 0; index < update.overlayCount; ++index) {
        GpuCell& cell = cells.mut(rowIndex + update.overlayColumn + index);
        cell.strip = stripNone;
        cell.stripStride = 0;
    }
    const size_t count = shaper.shapeCells(update.overlayCells, update.overlayCount, update.overlayColumn, spanScratch.mutData());
    for (size_t index = 0; index < count; ++index) {
        applySpanStrips(rowIndex, spanScratch[index], frame.columns);
    }
}

u32 MetalRendererImpl::assignStrips(const TerminalUpdate& update, const PaneFrame& frame) {
    Screen& shapes = *update.shapes;
    SpanShaper& shaper = *composer.shaper;
    spanScratch.clear();
    spanScratch.grow(frame.columns);
    while (spanScratch.length() < frame.columns) {
        spanScratch.pushBack({});
    }
    // A shaping pass can collect the arenas and move every strip assigned
    // so far, so redo the walk until it closes within one generation.
    u32 generation;
    do {
        generation = shaper.spanGeneration();
        for (u16 row = 0; row < frame.rows; ++row) {
            assignRowStrips(shapes, shaper, row, frame);
        }
        overrideOverlayStrips(shaper, update, frame);
    } while (generation != shaper.spanGeneration());
    return generation;
}

const PaneFrame* MetalRendererImpl::paneAt(u16 column, u16 row) const {
    for (size_t index = 0; index < frameRects.length(); ++index) {
        const PaneFrame& frame = frameRects[index];
        if (column >= frame.cellX && column < frame.cellX + frame.columns && row >= frame.cellY && row < frame.cellY + frame.rows) {
            return &frame;
        }
    }
    return nullptr;
}

namespace {
    static Color blendDivider(Color foreground, Color background, u32 foreground255) {
        return {
            (u8)(((u32)(foreground.red) * foreground255 + (u32)(background.red) * (255 - foreground255)) / 255),
            (u8)(((u32)(foreground.green) * foreground255 + (u32)(background.green) * (255 - foreground255)) / 255),
            (u8)(((u32)(foreground.blue) * foreground255 + (u32)(background.blue) * (255 - foreground255)) / 255),
        };
    }
}

void MetalRendererImpl::fillSeparators(const PaneFrame* frames, size_t count) {
    // Cells no pane covers draw as the divider between splits: a thin
    // box-drawing line through the separator cell - a vertical stroke,
    // horizontal stroke or cross where a vertical separator column
    // meets a horizontal separator row -
    // in the theme's palette colour 8 blended toward the background
    // (the foreground when a scheme gives colour 8 the background
    // itself); beside the focused pane the blend runs brighter, in the
    // theme foreground. The rest of the cell stays padding colour, so
    // a split costs a stroke of ink, not a character cell. Cells with
    // no pane neighbour at all are plain padding.
    const Color dividerBase = clearPalette8 == clearBackground ? clearForeground : clearPalette8;
    const Color divider = blendDivider(dividerBase, clearBackground, 180);
    const Color dividerActive = blendDivider(clearForeground, clearBackground, 170);
    const PaneFrame* focused = nullptr;
    for (size_t index = 0; index < count; ++index) {
        if (frames[index].focused) {
            focused = &frames[index];
            break;
        }
    }
    const auto coveredAt = [&](int column, int row) {
        return column >= 0 && row >= 0 && column < (int)(cellColumns) && row < (int)(cellRows) && paneCoversAny(frames, count, column, row);
    };
    GpuCell padding;
    padding.background = packColor(clearBackground);
    padding.foreground = padding.background;
    for (u32 row = 0; row < cellRows; ++row) {
        for (u32 column = 0; column < cellColumns; ++column) {
            if (coveredAt((int)(column), (int)(row))) {
                continue;
            }
            const bool vertical = paneSeparatorColumn(frames, count, (int)(column));
            const bool horizontal = paneSeparatorRow(frames, count, (int)(row));
            if (!vertical && !horizontal) {
                cells.mut(row * cellColumns + column) = padding;
                continue;
            }
            const bool touchesFocused = focused != nullptr && paneBesideFocused(*focused, (int)(column), (int)(row));
            GpuCell separator = padding;
            separator.codepoint = vertical && horizontal ? 0x253c : vertical ? 0x2502 : 0x2500;
            separator.foreground = packColor(touchesFocused ? dividerActive : divider);
            cells.mut(row * cellColumns + column) = separator;
        }
    }
}

void MetalRendererImpl::materializeCells(const TerminalCell* input, GpuCell* outputCells, u16 count, u8 lineAttribute, const TerminalColors& colors) {
    CellExtraStore& extras = *composer.extras.store;
    const bool specialColors = colors.specialModes != 0;
    for (u16 index = 0; index < count; ++index) {
        const TerminalCell& cell = input[index];
        const u32 codepoint = cell.uc_pt ? cell.uc_pt : ' ';
        const u32 attributes = cellAttributes(cell);
        const u32 foreground = specialColors ? colors.resolveForegroundSpecial(cell).packed() : colors.resolvePacked(cell.foreground());
        const u32 background = specialColors ? colors.resolveBackgroundSpecial(cell).packed() : colors.resolvePacked(cell.background());
        u32 underlineColor = foreground;
        u32 hyperlink = 0;
        if (cell.hasExtra()) {
            const CellExtraView extra = extras.view(cell);
            hyperlink = extra.hyperlinkDisplayId;
            if (cell.underlined() && extra.underlineColor != cell.foreground()) {
                underlineColor = colors.resolvePacked(extra.underlineColor);
            }
        } else if (cell.underlined() && cell.inlineUnderlineColor() != cell.foreground()) {
            underlineColor = colors.resolvePacked(cell.inlineUnderlineColor());
        }

        // The strip reference arrives in the row pass that follows the
        // span materialization; a cell it skips has none.
        outputCells[index] = {
            codepoint,
            attributes,
            foreground,
            background,
            underlineColor,
            hyperlink,
            stripNone,
            0,
            cell.semantic,
            lineAttribute,
        };
    }
}

bool MetalRendererImpl::ensureCellBuffer(PresentationFrame& frame, size_t count) {
    if (frame.cellCapacity >= count) {
        return true;
    }
    [frame.cellBuffer release];
    frame.cellBuffer = [device newBufferWithLength:count * sizeof(GpuCellUpdate) options:MTLResourceStorageModeShared];
    if (frame.cellBuffer == nil) {
        frame.cellCapacity = 0;
        return false;
    }
    frame.cellCapacity = count;
    return true;
}

void MetalRendererImpl::waitFrames() {
    for (PresentationFrame& frame : frames) {
        if (frame.commandBuffer != nil) {
            [frame.commandBuffer waitUntilCompleted];
            [frame.commandBuffer release];
            frame.commandBuffer = nil;
        }
    }
    // Completion handlers run concurrently with waitUntilCompleted
    // returning; drain them before anyone frees what they touch.
    while (stdAtomicFetch(&inflightPresents, __ATOMIC_ACQUIRE) != 0) {
        sched_yield();
    }
}

void MetalRendererImpl::destroyTargets() {
    waitFrames();
    outputWidth = 0;
    outputHeight = 0;
}

bool MetalRendererImpl::ensureTargets(u32 width, u32 height) {
    if (outputWidth == width && outputHeight == height) {
        return true;
    }
    // Drain in-flight frames before changing the drawable size so no queued
    // command buffer still targets a drawable of the old size.
    waitFrames();
    metalLayer.drawableSize = CGSizeMake(width, height);
    outputWidth = width;
    outputHeight = height;
    currentFrame = 0;
    return true;
}

u32 MetalRendererImpl::buildCellUpdates(PresentationFrame& frame) {
    const u32 count = (u32)(cells.length());
    if (!ensureCellBuffer(frame, count)) {
        return 0;
    }
    auto* const updates = (GpuCellUpdate*)(frame.cellBuffer.contents);
    u32 updateCount = 0;
    for (u32 sourceIndex = 0; sourceIndex < count; ++sourceIndex) {
        const u32 sourceRow = sourceIndex / cellColumns;
        const u32 sourceColumn = sourceIndex - sourceRow * cellColumns;
        const u32 rowIndex = sourceRow * cellColumns;
        const u8 lineAttribute = (u8)(cells[sourceIndex].lineAttribute);
        if (lineAttribute == 0) {
            GpuCell cell = cells[sourceIndex];
            if ((cell.attributes & gpuDoubleWidth) != 0 && (sourceColumn + 1 >= cellColumns || (cells[sourceIndex + 1].attributes & gpuDoubleWidthContinuation) == 0)) {
                cell.attributes &= ~gpuDoubleWidth;
            }
            updates[updateCount++] = {sourceIndex, sourceIndex, cell};
            continue;
        }
        // Double-size lines double within their pane: the mapping is
        // pane-local, so a split pane's wide text cannot spill into its
        // neighbour.
        const PaneFrame* const pane = paneAt((u16)(sourceColumn), (u16)(sourceRow));
        if (pane == nullptr) {
            continue;
        }
        const u32 localColumn = sourceColumn - pane->cellX;
        const u32 outputColumn = pane->cellX + localColumn * 2;
        if (localColumn * 2 >= pane->columns) {
            continue;
        }
        updates[updateCount++] = {sourceIndex, rowIndex + outputColumn, cells[sourceIndex]};
        if (localColumn * 2 + 1 < pane->columns) {
            updates[updateCount++] = {sourceIndex, rowIndex + outputColumn + 1, cells[sourceIndex]};
        }
    }
    return updateCount;
}

u32 MetalRendererImpl::packColor(Color color) {
    return (u32)(color.red) | ((u32)(color.green) << 8) | ((u32)(color.blue) << 16);
}

void MetalRendererImpl::capture(const TerminalUpdate& update, const PaneFrame& frame) {
    state.cursor = update.cursor;
    state.cursor.posX += (i32)(frame.cellX);
    state.cursor.posY += (i32)(frame.cellY);
    state.selection = update.snappedSelection;
    state.selection.tl.x += (i32)(frame.cellX);
    state.selection.tl.y += (i32)(frame.cellY);
    state.selection.br.x += (i32)(frame.cellX);
    state.selection.br.y += (i32)(frame.cellY);
    state.paneColumns = packPaneColumns(frame);
    state.selectionForeground = update.selectionForeground;
    state.selectionBackground = update.selectionBackground;
    state.selectionColorMask = update.selectionColorMask;
    state.hoveredHyperlink = update.hoveredHyperlink;
    state.hoveredLinkBegin = update.hoveredLinkBegin;
    state.hoveredLinkEnd = update.hoveredLinkEnd;
    state.screenReverse = update.screenReverse;
    state.blinkVisible = update.blinkVisible;
    state.cursorBlink = update.cursorBlink;
    stateValid = true;
}

bool MetalRendererImpl::draw() {
    if (!ready || !stateValid || cells.empty() || outputWidth == 0 || outputHeight == 0) {
        return false;
    }
    // Transaction-synchronous presents are for live resize only, where
    // bounds and contents must commit together. Everywhere else the
    // present is asynchronous: a flooding child must not serialize the
    // parser behind vsync (the wall-time gap of the cat benchmark).
    const bool transactional = composer.window != nullptr && composer.window->inLiveResize();
    if (transactional != transactionalPresent) {
        if (transactional) {
            // Entering a resize: let the async presents land first so
            // the transactional frame is the newest.
            while (stdAtomicFetch(&inflightPresents, __ATOMIC_ACQUIRE) != 0) {
                sched_yield();
            }
        }
        metalLayer.presentsWithTransaction = transactional ? YES : NO;
        transactionalPresent = transactional;
    }
    if (!transactional && stdAtomicFetch(&inflightPresents, __ATOMIC_ACQUIRE) >= 2) {
        // Drawables are busy: skip without blocking. The caller retries
        // on the next frame callback and the retained cells redraw
        // everything then.
        return false;
    }
    PresentationFrame& frame = frames[currentFrame];
    if (frame.commandBuffer != nil) {
        [frame.commandBuffer waitUntilCompleted];
        [frame.commandBuffer release];
        frame.commandBuffer = nil;
    }

    const u32 updateCount = buildCellUpdates(frame);
    if (updateCount == 0) {
        return false;
    }
    id<CAMetalDrawable> drawable = [metalLayer nextDrawable];
    if (drawable == nil) {
        return false;
    }
    id<MTLTexture> target = drawable.texture;
    id<MTLCommandBuffer> commandBuffer = [queue commandBuffer];
    if (commandBuffer == nil) {
        return false;
    }
    [commandBuffer retain];
    frame.commandBuffer = commandBuffer;

    MTLRenderPassDescriptor* clearPass = [MTLRenderPassDescriptor renderPassDescriptor];
    clearPass.colorAttachments[0].texture = target;
    clearPass.colorAttachments[0].loadAction = MTLLoadActionClear;
    clearPass.colorAttachments[0].storeAction = MTLStoreActionStore;
    clearPass.colorAttachments[0].clearColor = MTLClearColorMake(clearBackground.red / 255.0, clearBackground.green / 255.0, clearBackground.blue / 255.0, 1.0);
    id<MTLRenderCommandEncoder> clear = [commandBuffer renderCommandEncoderWithDescriptor:clearPass];
    [clear endEncoding];

    const PushConstants constants{
        composer.geometry.cellPixelWidth,
        composer.geometry.cellPixelHeight,
        composer.boxDrawingStroke(),
        composer.geometry.columns,
        composer.geometry.rows,
        outputWidth,
        outputHeight,
        composer.layout.originX,
        composer.layout.originY,
        packColor(state.cursor.color),
        state.cursor.posX,
        state.cursor.posY,
        (u32)(state.cursor.style),
        state.screenReverse ? 1u : 0u,
        state.selection.tl.x,
        state.selection.tl.y,
        state.selection.br.x,
        state.selection.br.y,
        state.selection.rectangular ? 1u : 0u,
        composer.opts->showWraps ? 1u : 0u,
        packColor(state.selectionForeground),
        packColor(state.selectionBackground),
        state.selectionColorMask,
        state.blinkVisible ? 1u : 0u,
        state.cursorBlink ? 1u : 0u,
        state.hoveredHyperlink,
        state.hoveredLinkBegin,
        state.hoveredLinkEnd,
        updateCount,
        composer.opts->cursorKeepSelectionFg ? 1u : 0u,
        state.paneColumns,
    };

    // The spirv-cross assignment for this shader: push constants at
    // buffer 0, the color arena at 1, the mask arena at 2, the cell
    // updates at 3, the drawable at texture 0.
    id<MTLComputeCommandEncoder> compute = [commandBuffer computeCommandEncoder];
    [compute setComputePipelineState:pipeline];
    [compute setBytes:&constants length:sizeof(constants) atIndex:0];
    [compute setBuffer:colorArena offset:0 atIndex:1];
    [compute setBuffer:maskArena offset:0 atIndex:2];
    [compute setBuffer:frame.cellBuffer offset:0 atIndex:3];
    [compute setTexture:target atIndex:0];
    [compute dispatchThreads:MTLSizeMake(updateCount, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [compute endEncoding];

    if (transactional) {
        // Present synchronously into the current CoreAnimation
        // transaction, so bounds and contents commit together. draw()
        // only ever runs on the main thread, which the layout engine
        // requires for an in-transaction present.
        [commandBuffer commit];
        [commandBuffer waitUntilScheduled];
        [drawable present];
    } else {
        stdAtomicAddAndFetch(&inflightPresents, 1, __ATOMIC_ACQ_REL);
        MetalRendererImpl* const renderer = this;
        [commandBuffer addCompletedHandler:^(id<MTLCommandBuffer>) {
          stdAtomicSubAndFetch(&renderer->inflightPresents, 1, __ATOMIC_ACQ_REL);
        }];
        [commandBuffer presentDrawable:drawable];
        [commandBuffer commit];
    }
    currentFrame = (currentFrame + 1) % framesInFlight;
    return true;
}

bool MetalRendererImpl::repaint() {
    return draw();
}

bool MetalRendererImpl::update(const TerminalUpdate& update) {
    const PaneFrame frame{
        .update = &update,
        .columns = composer.geometry.columns,
        .rows = composer.geometry.rows,
        .cellX = 0,
        .cellY = 0,
        .focused = true,
    };
    return updatePanes(&frame, 1);
}

bool MetalRendererImpl::updatePanes(const PaneFrame* frames, size_t count) {
    for (;;) {
        try {
            return updatePanesOnce(frames, count);
        } catch (const FontFaceMiss& miss) {
            // Lost-surface style: adopt a face for the missed cluster (or
            // record that nothing serves it) and re-run the frame.
            composer.fonts->adoptFaceFor(miss);
        }
    }
}

bool MetalRendererImpl::updatePanesOnce(const PaneFrame* frames, size_t count) {
    if (!ready || count == 0) {
        return false;
    }
    const u32 width = composer.layout.pixelWidth;
    const u32 height = composer.layout.pixelHeight;
    const size_t cellCount = (size_t)(composer.geometry.columns) * composer.geometry.rows;
    if (width == 0 || height == 0 || cellCount == 0 || !ensureTargets(width, height)) {
        return false;
    }
    size_t focusedIndex = 0;
    for (size_t index = 0; index < count; ++index) {
        if (frames[index].focused) {
            focusedIndex = index;
            break;
        }
    }
    const bool windowChanged = !structureValid || cellColumns != composer.geometry.columns || cellRows != composer.geometry.rows || cells.length() != cellCount;
    // A pane whose rectangle moved or resized needs every row before
    // its retained cells mean anything; a pane that kept its rectangle
    // redraws from retention. Demanding full rows from every pane after
    // any structural change would reject forever: closing one pane
    // leaves the others' rectangles (and terminals) untouched, so they
    // never re-emit.
    Vector<u8>& paneIdentity = paneIdentityScratch;
    paneIdentity.clear();
    paneIdentity.zero(count);
    for (size_t index = 0; index < count; ++index) {
        const PaneFrame& frame = frames[index];
        // A rect outside the window grid would write past the retained
        // cells; refuse the frame instead of corrupting memory.
        if ((u32)(frame.cellX) + frame.columns > composer.geometry.columns || (u32)(frame.cellY) + frame.rows > composer.geometry.rows) {
            return false;
        }
        const PaneFrame* const previous = index < frameRects.length() ? &frameRects[index] : nullptr;
        // A different pane in this slot: its retained cells describe
        // the previous occupant. Unlike a moved/resized rectangle this
        // demands no full rows - the session re-exposes the new
        // occupant on the structural change that moved it here, and
        // until its rows land the slot blanks below rather than
        // presenting another terminal's text.
        if (previous != nullptr && previous->paneId != 0 && frame.paneId != 0 && previous->paneId != frame.paneId) {
            paneIdentity.mut(index) = 1;
        }
        const bool paneChanged = windowChanged || previous == nullptr || previous->columns != frame.columns || previous->rows != frame.rows || previous->cellX != frame.cellX || previous->cellY != frame.cellY;
        if (!paneChanged) {
            continue;
        }
        if (frame.update == nullptr || frame.update->colors == nullptr || frame.update->rowCount != frame.rows) {
            return false;
        }
        for (size_t rowAt = 0; rowAt < frame.update->rowCount; ++rowAt) {
            if (frame.update->rows[rowAt].cells == nullptr || frame.update->rows[rowAt].row != rowAt) {
                return false;
            }
        }
    }
    for (size_t index = 0; index < count; ++index) {
        const PaneFrame& frame = frames[index];
        if (frame.update == nullptr) {
            continue;
        }
        const TerminalUpdate& update = *frame.update;
        if (update.colors == nullptr) {
            return false;
        }
        for (size_t rowAt = 0; rowAt < update.rowCount; ++rowAt) {
            if (update.rows[rowAt].cells == nullptr || update.rows[rowAt].row >= frame.rows) {
                return false;
            }
        }
        if (update.overlayCount != 0 && update.overlayCells != nullptr && (update.overlayRow >= frame.rows || (size_t)(update.overlayColumn) + update.overlayCount > frame.columns)) {
            return false;
        }
    }
    if (frames[focusedIndex].update != nullptr && frames[focusedIndex].update->colors != nullptr) {
        // The padding follows the live default background (OSC 11).
        clearBackground = frames[focusedIndex].update->colors->defaultBackground;
        clearForeground = frames[focusedIndex].update->colors->defaultForeground;
        clearPalette8 = frames[focusedIndex].update->colors->palette[8];
    }
    if (windowChanged) {
        cells.zero(cellCount);
        cellColumns = composer.geometry.columns;
        cellRows = composer.geometry.rows;
        structureValid = true;
    }
    frameRects.clear();
    for (size_t index = 0; index < count; ++index) {
        frameRects.pushBack(frames[index]);
    }
    fillSeparators(frames, count);
    // Slots a different pane now owns: blank the previous occupant's
    // cells before this frame's rows materialize over them.
    for (size_t index = 0; index < count; ++index) {
        if (paneIdentity[index] == 0) {
            continue;
        }
        const PaneFrame& frame = frames[index];
        for (u32 rowAt = 0; rowAt < frame.rows; ++rowAt) {
            const u32 destRow = ((u32)(frame.cellY) + rowAt) * cellColumns + frame.cellX;
            for (u16 column = 0; column < frame.columns; ++column) {
                cells.mut(destRow + column) = GpuCell{};
            }
        }
    }
    const u32 generationAtStart = composer.shaper != nullptr ? composer.shaper->spanGeneration() : stripGeneration;
    for (size_t index = 0; index < count; ++index) {
        const PaneFrame& frame = frames[index];
        if (frame.update == nullptr) {
            continue;
        }
        const TerminalUpdate& update = *frame.update;
        for (size_t rowAt = 0; rowAt < update.rowCount; ++rowAt) {
            const TerminalRow& row = update.rows[rowAt];
            const u32 destRow = ((u32)(frame.cellY) + (u32)(row.row)) * cellColumns + frame.cellX;
            materializeCells(row.cells, cells.mutData() + destRow, frame.columns, row.lineAttribute, *update.colors);
        }
        if (update.overlayCount != 0 && update.overlayCells != nullptr && update.overlayRow < frame.rows && (size_t)(update.overlayColumn) + update.overlayCount <= frame.columns) {
            // The preview covers the row content beneath it.
            const u32 destRow = ((u32)(frame.cellY) + (u32)(update.overlayRow)) * cellColumns + frame.cellX + update.overlayColumn;
            materializeCells(update.overlayCells, cells.mutData() + destRow, update.overlayCount, 0, *update.colors);
        }
    }
    // One shared shaper serves every pane: shaping a later pane can
    // collect the arenas and move the strips an earlier pane was just
    // assigned, so redo the shaping pass over every pane until a whole
    // pass completes within one generation (assignStrips already
    // closes its own pane within one generation; this closes the
    // frame).
    u32 arenaGeneration = stripGeneration;
    bool shaped = false;
    if (composer.shaper != nullptr) {
        u32 passBegin;
        do {
            passBegin = composer.shaper->spanGeneration();
            shaped = false;
            for (size_t index = 0; index < count; ++index) {
                const PaneFrame& frame = frames[index];
                if (frame.update == nullptr || frame.update->shapes == nullptr) {
                    continue;
                }
                arenaGeneration = assignStrips(*frame.update, frame);
                shaped = true;
            }
        } while (shaped && passBegin != composer.shaper->spanGeneration());
    }
    if (shaped && composer.shaper->spanGeneration() != generationAtStart) {
        // The collection above also stranded the strip offsets of any
        // pane that carried no shapes this frame: its retained cells
        // point into the dead arena. Ask those terminals for a full
        // expose and refuse this frame; the caller retries with their
        // rows present and the pass above binds every pane fresh.
        // (No terminal to ask - a synthetic frame - accepts the frame
        // rather than rejecting it forever.)
        bool stranded = false;
        for (size_t index = 0; index < count; ++index) {
            const PaneFrame& frame = frames[index];
            if ((frame.update == nullptr || frame.update->shapes == nullptr) && frame.terminal != nullptr) {
                frame.terminal->activate();
                stranded = true;
            }
        }
        if (stranded) {
            return false;
        }
    }
    if (shaped && !uploadArenas(*composer.shaper, arenaGeneration)) {
        return false;
    }
    if (frames[focusedIndex].update != nullptr) {
        capture(*frames[focusedIndex].update, frames[focusedIndex]);
    }
    return draw();
}

Renderer* createMetalRenderer(Composer& composer, stl::ObjPool& pool, const plt::RenderContext& context) {
    if (context.backend != plt::RenderBackend::Cocoa || context.connection == nullptr) {
        return nullptr;
    }
    auto* const renderer = pool.make<MetalRendererImpl>(composer, (CAMetalLayer*)(context.connection));
    if (!renderer->initialize()) {
        return nullptr;
    }
    composer.fontChangedListeners.pushBack(pool.make<CallMetalFontChanged>(renderer));
    return renderer;
}
