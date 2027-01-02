/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include "options.h"
#include "composer.h"
#include "font_pack.h"
#include "span_shaper.h"
#include "font_embedded.h"
#include "font_resolver.h"
#include "render_reference.h"

#include <lib/vterm/vterm.h>
#include <lib/vterm/screen.h>
#include <lib/vterm/cell_extra_store.h>

#include <std/tst/ut.h>
#include <std/lib/vector.h>
#include <std/mem/obj_pool.h>

#include <plt/platform_headless.h>

using namespace stl;

namespace {
    struct FakeFontpack final: public Fontpack {
        u16 getPx() const override;
        u16 getPy() const override;
        float boxDrawingStroke() const override;
        bool hasBold() const override;
        bool hasItalic() const override;
        bool hasBoldItalic() const override;
        Font* resolveFace(const u32* codepoints, size_t count) override;
        void adoptFaceFor(const FontFaceMiss& miss) override;
        Font* styledFace(Font* face, FontStyle style) const override;
    };

    static void configure(Composer& composer, FakeFontpack& fonts, u16 columns, u16 rows, u16 glyphWidth, u16 glyphHeight) {
        composer.fonts = &fonts;
        composer.geometry.setCellPixelSize(glyphWidth, glyphHeight);
        composer.extras.replace(CellExtraStore::create(composer.extras, *composer.pool));
        composer.resizeWindow((u16)(columns * glyphWidth + 2 * composer.layout.borderPixels), (u16)(rows * glyphHeight + 2 * composer.layout.borderPixels));
        composer.shaper = SpanShaper::create(composer, *composer.pool);
    }

    static Color pixel(const ReferenceImage& image, u16 x, u16 y) {
        const size_t index = 3 * ((size_t)(y)*image.width + x);
        return {
            image.pixels[index],
            image.pixels[index + 1],
            image.pixels[index + 2],
        };
    }

    static Color cellPixel(const ReferenceImage& image, u16 x, u16 y) {
        return pixel(image, x, y);
    }

    static TerminalCell coloredCell(Color foreground, Color background) {
        TerminalCell cell{};
        cell.setForeground(CellColor::direct(foreground));
        cell.setBackground(CellColor::direct(background));
        return cell;
    }

    struct ReferenceFixture {
        explicit ReferenceFixture(Composer& composer) {
            const size_t bytes = (size_t)(composer.layout.pixelWidth) * composer.layout.pixelHeight * 3;
            while (pixels.length() < bytes) {
                pixels.pushBack(0);
            }
            target.pixels = pixels.mutData();
            target.length = pixels.length();
            target.width = composer.layout.pixelWidth;
            target.height = composer.layout.pixelHeight;
            target.stride = composer.layout.pixelWidth * 3;
            renderer = ReferenceRenderer::create(
                composer,
                *rendererPool,
                {
                    .backend = plt::RenderBackend::Headless,
                    .connection = nullptr,
                    .window = &target,
                }
            );
        }

        ReferenceFixture* operator->() {
            return this;
        }

        ReferenceImage render(const TerminalUpdate& update) {
            return renderer->update(update) ? renderer->image() : ReferenceImage{};
        }

        Vector<u8> pixels;
        plt::HeadlessRenderTarget target;
        stl::ObjPool::Ref rendererPool = stl::ObjPool::fromMemory();
        ReferenceRenderer* renderer;
    };

    struct ScreenFixture {
        ScreenFixture(u16 columns, u16 rows);

        void writeText(u16 row, u16 column, const char* text, const TerminalCell& attrs);
        TerminalUpdate capture();

        ObjPool::Ref pool = ObjPool::fromMemory();
        TerminalColors colors;
        Composer* composer = nullptr;
        Screen* screen = nullptr;
        Vector<TerminalRow> rows;
    };

    static bool cellHasInk(const ReferenceImage& image, u16 glyphWidth, u16 glyphHeight, u16 cell, Color background) {
        for (u16 y = 0; y < glyphHeight; ++y) {
            for (u16 x = 0; x < glyphWidth; ++x) {
                if (!(cellPixel(image, (u16)(cell * glyphWidth + x), y) == background)) {
                    return true;
                }
            }
        }
        return false;
    }
}

ScreenFixture::ScreenFixture(u16 columns, u16 rows) {
    colors.defaultForeground = {1, 2, 3};
    colors.defaultBackground = {4, 5, 6};
    composer = pool->make<Composer>(pool.mutPtr());
    // Only the embedded resolver: the tests must not depend on system
    // fonts.
    while (!composer->fontResolvers.empty()) {
        composer->fontResolvers.popFront();
    }
    composer->fontResolvers.pushBack(createEmbeddedFontResolver(*composer));
    composer->fonts = Fontpack::create(*composer, *pool, nullptr, 0, nullptr, 0, 16);
    composer->geometry.setCellPixelSize(composer->fonts->getPx(), composer->fonts->getPy());
    composer->extras.replace(CellExtraStore::create(composer->extras, *composer->pool));
    composer->resizeWindow((u16)(columns * composer->geometry.cellPixelWidth + 2 * composer->layout.borderPixels), (u16)(rows * composer->geometry.cellPixelHeight + 2 * composer->layout.borderPixels));
    composer->shaper = SpanShaper::create(*composer, *pool);
    screen = Screen::createPrimary(composer->extras, *pool, columns, rows, &colors, 8);
}

void ScreenFixture::writeText(u16 row, u16 column, const char* text, const TerminalCell& attrs) {
    for (size_t index = 0; text[index] != 0; ++index) {
        const u32 codepoint = (u32)(u8)(text[index]);
        screen->writeGrapheme(row, (u16)(column + index), &codepoint, 1, false, attrs, 0, 0, attrs);
    }
}

TerminalUpdate ScreenFixture::capture() {
    screen->expose();
    rows.grow((size_t)(composer->geometry.rows));
    const ScreenFrame frame = screen->captureFrame(rows.mutData());
    TerminalUpdate update;
    update.rows = rows.data();
    update.rowCount = frame.damagedRows;
    update.colors = &colors;
    update.shapes = screen;
    return update;
}

u16 FakeFontpack::getPx() const {
    return 0;
}

u16 FakeFontpack::getPy() const {
    return 0;
}

float FakeFontpack::boxDrawingStroke() const {
    return 0.0f;
}

bool FakeFontpack::hasBold() const {
    return true;
}

bool FakeFontpack::hasItalic() const {
    return true;
}

bool FakeFontpack::hasBoldItalic() const {
    return true;
}

Font* FakeFontpack::styledFace(Font* face, FontStyle) const {
    return face;
}

Font* FakeFontpack::resolveFace(const u32*, size_t) {
    return nullptr;
}

void FakeFontpack::adoptFaceFor(const FontFaceMiss&) {
}

STD_TEST_SUITE(ReferenceRenderer) {
    STD_TEST(RejectsMismatchedCellCount) {
        auto pool = ObjPool::fromMemory();
        Composer& composer = *pool->make<Composer>(pool.mutPtr());
        FakeFontpack fonts;
        configure(composer, fonts, 1, 1, 1, 1);
        ReferenceFixture renderer(composer);
        TerminalColors colors;
        TerminalUpdate update;
        update.colors = &colors;

        const ReferenceImage image = renderer->render(update);

        STD_INSIST(image.pixels == nullptr);
        STD_INSIST(image.length == 0);
    }

    STD_TEST(ScreenStripsBlendInkOverBackground) {
        ScreenFixture fx(4, 1);
        TerminalCell attrs{};
        attrs.setForeground(CellColor::direct({255, 0, 0}));
        attrs.setBackground(CellColor::direct({0, 0, 255}));
        fx.writeText(0, 0, "a", attrs);
        ReferenceFixture renderer(*fx.composer);

        const ReferenceImage image = renderer->render(fx.capture());

        STD_INSIST(image.pixels != nullptr);
        const u16 width = fx.composer->geometry.cellPixelWidth;
        const u16 height = fx.composer->geometry.cellPixelHeight;
        // The glyph cell blends ink toward the foreground; a solid-core
        // pixel is nearly pure red.
        bool solid = false;
        bool background = false;
        for (u16 y = 0; y < height; ++y) {
            for (u16 x = 0; x < width; ++x) {
                const Color pixel = cellPixel(image, x, y);
                solid = solid || (pixel.red > 200 && pixel.blue < 60);
                background = background || pixel == Color{0, 0, 255};
            }
        }
        STD_INSIST(solid);
        STD_INSIST(background);
        // The blank neighbour renders the default background exactly.
        for (u16 y = 0; y < height; ++y) {
            for (u16 x = 0; x < width; ++x) {
                STD_INSIST((cellPixel(image, (u16)(width + x), y) == Color{4, 5, 6}));
            }
        }
    }

    STD_TEST(InverseAndScreenReverseCancelEachOther) {
        auto pool = ObjPool::fromMemory();
        Composer& composer = *pool->make<Composer>(pool.mutPtr());
        FakeFontpack fonts;
        configure(composer, fonts, 1, 1, 1, 1);
        ReferenceFixture renderer(composer);
        TerminalColors colors;
        TerminalCell cell = coloredCell({255, 0, 0}, {0, 0, 255});
        cell.inverse = true;
        TerminalRow row{&cell, 0, 0};
        TerminalUpdate update;
        update.rows = &row;
        update.rowCount = 1;
        update.colors = &colors;

        // No strips reach this renderer, so the cell paints its
        // background: the inverted foreground, then the original
        // background when screen reverse cancels the inversion.
        ReferenceImage image = renderer->render(update);
        STD_INSIST((cellPixel(image, 0, 0) == Color{255, 0, 0}));

        update.screenReverse = true;
        image = renderer->render(update);
        STD_INSIST((cellPixel(image, 0, 0) == Color{0, 0, 255}));
    }

    STD_TEST(AppliesSparseUpdatesToRetainedCells) {
        auto pool = ObjPool::fromMemory();
        Composer& composer = *pool->make<Composer>(pool.mutPtr());
        FakeFontpack fonts;
        configure(composer, fonts, 2, 1, 1, 1);
        ReferenceFixture renderer(composer);
        TerminalColors colors;
        TerminalCell initial[2]{};
        initial[0].setBackground(CellColor::direct({10, 20, 30}));
        initial[1].setBackground(CellColor::direct({40, 50, 60}));
        TerminalRow row{initial, 0, 0};
        TerminalUpdate update;
        update.rows = &row;
        update.rowCount = 1;
        update.colors = &colors;

        ReferenceImage image = renderer->render(update);
        STD_INSIST((cellPixel(image, 0, 0) == Color{10, 20, 30}));
        STD_INSIST((cellPixel(image, 1, 0) == Color{40, 50, 60}));

        // A frame with no damaged rows leaves the retained cells alone.
        initial[1].setBackground(CellColor::direct({70, 80, 90}));
        image = renderer->render(update);
        STD_INSIST((cellPixel(image, 1, 0) == Color{70, 80, 90}));
        update.rowCount = 0;
        initial[1].setBackground(CellColor::direct({40, 50, 60}));
        image = renderer->render(update);

        STD_INSIST((cellPixel(image, 0, 0) == Color{10, 20, 30}));
        STD_INSIST((cellPixel(image, 1, 0) == Color{70, 80, 90}));
    }

    STD_TEST(AppliesSelectionColors) {
        auto pool = ObjPool::fromMemory();
        Composer& composer = *pool->make<Composer>(pool.mutPtr());
        FakeFontpack fonts;
        configure(composer, fonts, 1, 1, 2, 1);
        ReferenceFixture renderer(composer);
        TerminalColors colors;
        TerminalCell cell = coloredCell({255, 0, 0}, {0, 0, 255});
        TerminalRow row{&cell, 0, 0};
        TerminalUpdate update;
        update.rows = &row;
        update.rowCount = 1;
        update.colors = &colors;
        update.snappedSelection = Rect(0, 0);
        update.selectionColorMask = 3;
        update.selectionForeground = {1, 2, 3};
        update.selectionBackground = {4, 5, 6};

        const ReferenceImage image = renderer->render(update);

        STD_INSIST((cellPixel(image, 0, 0) == Color{4, 5, 6}));
        STD_INSIST((cellPixel(image, 1, 0) == Color{4, 5, 6}));
    }

    STD_TEST(CursorKeepsSelectedForegroundWhenEnabled) {
        ScreenFixture fx(1, 1);
        TerminalCell attrs = coloredCell({255, 0, 0}, {0, 0, 255});
        // An overline gives exact foreground pixels without glyph antialiasing.
        attrs.overline = true;
        fx.writeText(0, 0, " ", attrs);
        Options options;
        fx.composer->setOptions(&options);
        ReferenceFixture renderer(*fx.composer);
        TerminalUpdate update = fx.capture();
        update.snappedSelection = Rect(0, 0);
        update.cursor.color = {0, 255, 0};
        update.cursor.style = TerminalCursor::Style::filled_block;
        const auto checkColors = [&](Color foreground) {
            const ReferenceImage image = renderer->render(update);
            STD_INSIST(image.pixels != nullptr);
            STD_INSIST(cellPixel(image, 0, 0) == foreground);
            STD_INSIST(cellPixel(image, 0, 1) == update.cursor.color);
        };

        checkColors({255, 0, 0});
        options.cursorKeepSelectionFg = true;
        checkColors({0, 0, 255});
        update.snappedSelection = {};
        checkColors({0, 0, 255});
    }

    STD_TEST(CursorKeepsReverseVideoForegroundWhenEnabled) {
        ScreenFixture fx(1, 1);
        TerminalCell attrs = coloredCell({255, 0, 0}, {0, 0, 255});
        attrs.inverse = true;
        attrs.overline = true;
        fx.writeText(0, 0, " ", attrs);
        Options options;
        fx.composer->setOptions(&options);
        ReferenceFixture renderer(*fx.composer);
        TerminalUpdate update = fx.capture();
        update.cursor.color = {0, 255, 0};
        update.cursor.style = TerminalCursor::Style::filled_block;
        const auto checkColors = [&](Color foreground) {
            const ReferenceImage image = renderer->render(update);
            STD_INSIST(image.pixels != nullptr);
            STD_INSIST(cellPixel(image, 0, 0) == foreground);
            STD_INSIST(cellPixel(image, 0, 1) == update.cursor.color);
        };

        checkColors({255, 0, 0});
        options.cursorKeepSelectionFg = true;
        checkColors({0, 0, 255});
        attrs.inverse = false;
        fx.writeText(0, 0, " ", attrs);
        update = fx.capture();
        update.cursor.color = {0, 255, 0};
        update.cursor.style = TerminalCursor::Style::filled_block;
        checkColors({0, 0, 255});
    }

    STD_TEST(SelectionOfWideContinuationHighlightsWholeGlyph) {
        auto pool = ObjPool::fromMemory();
        Composer& composer = *pool->make<Composer>(pool.mutPtr());
        FakeFontpack fonts;
        configure(composer, fonts, 2, 1, 1, 1);
        ReferenceFixture renderer(composer);
        TerminalColors colors;
        TerminalCell cells[2]{
            coloredCell({255, 0, 0}, {0, 0, 255}),
            coloredCell({255, 0, 0}, {0, 0, 255}),
        };
        cells[0].dwidth = true;
        cells[1].dwidth_cont = true;
        TerminalRow row{cells, 0, 0};
        TerminalUpdate update;
        update.rows = &row;
        update.rowCount = 1;
        update.colors = &colors;
        update.snappedSelection = Rect(1, 0, 2, 0);
        update.snappedSelection.rectangular = true;
        update.selectionColorMask = 2;
        update.selectionBackground = {4, 5, 6};

        const ReferenceImage image = renderer->render(update);

        STD_INSIST((cellPixel(image, 0, 0) == Color{4, 5, 6}));
        STD_INSIST((cellPixel(image, 1, 0) == Color{4, 5, 6}));
    }

    STD_TEST(GraphemeClusterRendersInkFromStrips) {
        ScreenFixture fx(2, 1);
        TerminalCell attrs{};
        attrs.setForeground(CellColor::defaultForeground());
        attrs.setBackground(CellColor::defaultBackground());
        const u32 codepoints[] = {'a', 0x0301};
        fx.screen->writeGrapheme(0, 0, codepoints, 2, false, attrs, 0, 0, attrs);
        ReferenceFixture renderer(*fx.composer);

        const ReferenceImage image = renderer->render(fx.capture());

        STD_INSIST(image.pixels != nullptr);
        STD_INSIST(cellHasInk(image, fx.composer->geometry.cellPixelWidth, fx.composer->geometry.cellPixelHeight, 0, {4, 5, 6}));
    }

    STD_TEST(ColorStripCompositesOverBackground) {
        ScreenFixture fx(4, 1);
        TerminalCell attrs{};
        attrs.setForeground(CellColor::defaultForeground());
        attrs.setBackground(CellColor::defaultBackground());
        const u32 emoji = 0x1f600;
        fx.screen->writeGrapheme(0, 0, &emoji, 1, true, attrs, 0, 0, attrs);
        ReferenceFixture renderer(*fx.composer);

        const ReferenceImage image = renderer->render(fx.capture());

        STD_INSIST(image.pixels != nullptr);
        const u16 width = fx.composer->geometry.cellPixelWidth;
        const u16 height = fx.composer->geometry.cellPixelHeight;
        size_t chromatic = 0;
        for (u16 y = 0; y < height; ++y) {
            for (u16 x = 0; x < 2 * width; ++x) {
                const Color pixel = cellPixel(image, x, y);
                const u8 high = pixel.red > pixel.green ? pixel.red : pixel.green;
                const u8 low = pixel.red < pixel.green ? pixel.red : pixel.green;
                chromatic += (high > pixel.blue ? high : pixel.blue) != (low < pixel.blue ? low : pixel.blue);
            }
        }
        STD_INSIST(chromatic > 16);
    }

    STD_TEST(PreeditOverlayCoversUnderlyingStrips) {
        ScreenFixture fx(4, 1);
        TerminalCell attrs{};
        attrs.setForeground(CellColor::defaultForeground());
        attrs.setBackground(CellColor::defaultBackground());
        fx.writeText(0, 0, "ab", attrs);
        ReferenceFixture renderer(*fx.composer);

        ReferenceImage image = renderer->render(fx.capture());
        STD_INSIST(image.pixels != nullptr);
        const u16 width = fx.composer->geometry.cellPixelWidth;
        const u16 height = fx.composer->geometry.cellPixelHeight;
        STD_INSIST(cellHasInk(image, width, height, 0, {4, 5, 6}));

        // A blank preedit window over the text hides its strips: the
        // covered cells fall back to their plain background.
        TerminalUpdate update = fx.capture();
        TerminalCell preedit[2]{attrs, attrs};
        update.overlayCells = preedit;
        update.overlayRow = 0;
        update.overlayColumn = 0;
        update.overlayCount = 2;

        image = renderer->render(update);
        STD_INSIST(image.pixels != nullptr);
        STD_INSIST(!cellHasInk(image, width, height, 0, {4, 5, 6}));
        STD_INSIST(!cellHasInk(image, width, height, 1, {4, 5, 6}));
    }
    STD_TEST(PaneUpdatesAcceptRetainedPanesAfterStructureChange) {
        auto pool = ObjPool::fromMemory();
        Composer& composer = *pool->make<Composer>(pool.mutPtr());
        FakeFontpack fonts;
        configure(composer, fonts, 5, 2, 1, 1);
        ReferenceFixture fixture(composer);
        TerminalColors colors;
        colors.defaultForeground = {255, 255, 255};
        colors.defaultBackground = {0, 0, 0};
        colors.palette[8] = {120, 120, 120};

        TerminalCell leftCells[4];
        TerminalCell rightCells[4];
        for (size_t at = 0; at < 4; ++at) {
            leftCells[at] = coloredCell({255, 255, 255}, {100, 0, 0});
            rightCells[at] = coloredCell({255, 255, 255}, {0, 0, 100});
        }
        TerminalRow leftRows[2] = {
            {leftCells, 0, 0},
            {leftCells + 2, 1, 0},
        };
        TerminalRow rightRows[2] = {
            {rightCells, 0, 0},
            {rightCells + 2, 1, 0},
        };
        TerminalUpdate leftUpdate;
        leftUpdate.rows = leftRows;
        leftUpdate.rowCount = 2;
        leftUpdate.colors = &colors;
        TerminalUpdate rightUpdate;
        rightUpdate.rows = rightRows;
        rightUpdate.rowCount = 2;
        rightUpdate.colors = &colors;

        PaneFrame frames[2] = {
            {.update = &leftUpdate, .columns = 2, .rows = 2, .cellX = 0, .cellY = 0, .focused = false},
            {.update = &rightUpdate, .columns = 2, .rows = 2, .cellX = 3, .cellY = 0, .focused = true},
        };
        STD_INSIST(fixture.renderer->updatePanes(frames, 2));
        ReferenceImage image = fixture.renderer->image();
        STD_INSIST(pixel(image, 0, 0) == (Color{100, 0, 0}));
        STD_INSIST(pixel(image, 4, 0) == (Color{0, 0, 100}));
        // The separator column carries the theme divider blend,
        // brightened beside the focused (right) pane.
        STD_INSIST(pixel(image, 2, 0) == (Color{170, 170, 170}));

        // A structural change whose left pane kept its rectangle: its
        // terminal emits nothing new, so the frame
        // must present from retention, with only the right pane's
        // damaged row repainting. Demanding full rows from the left
        // pane here froze the app on close-pane: every frame rejected,
        // forever.
        TerminalCell rightRowCells[2];
        rightRowCells[0] = coloredCell({255, 255, 255}, {0, 100, 0});
        rightRowCells[1] = coloredCell({255, 255, 255}, {0, 100, 0});
        TerminalRow rightPartial[1] = {{rightRowCells, 1, 0}};
        TerminalUpdate rightPartialUpdate;
        rightPartialUpdate.rows = rightPartial;
        rightPartialUpdate.rowCount = 1;
        rightPartialUpdate.colors = &colors;
        PaneFrame next[2] = {
            {.update = nullptr, .columns = 2, .rows = 2, .cellX = 0, .cellY = 0, .focused = true},
            {.update = &rightPartialUpdate, .columns = 2, .rows = 2, .cellX = 3, .cellY = 0, .focused = false},
        };
        STD_INSIST(fixture.renderer->updatePanes(next, 2));
        image = fixture.renderer->image();
        STD_INSIST(pixel(image, 0, 0) == (Color{100, 0, 0}));
        STD_INSIST(pixel(image, 3, 1) == (Color{0, 100, 0}));
        STD_INSIST(pixel(image, 3, 0) == (Color{0, 0, 100}));
    }
    STD_TEST(PaneSlotIdentityChangeBlanksRetainedCells) {
        // A slot's retained cells belong to the pane that owned the
        // slot. When a tab switch or a pane close puts a different
        // pane in the slot at the same rectangle, a partial (or
        // absent) update from the new pane must not amend the previous
        // occupant's text into a blend of two terminals: the slot
        // blanks and the new pane's rows redraw what they cover.
        auto pool = ObjPool::fromMemory();
        Composer& composer = *pool->make<Composer>(pool.mutPtr());
        FakeFontpack fonts;
        configure(composer, fonts, 5, 2, 1, 1);
        ReferenceFixture fixture(composer);
        TerminalColors colors;
        colors.defaultForeground = {255, 255, 255};
        colors.defaultBackground = {0, 0, 0};
        colors.palette[8] = {120, 120, 120};

        TerminalCell leftCells[4];
        TerminalCell rightCells[4];
        for (size_t at = 0; at < 4; ++at) {
            leftCells[at] = coloredCell({255, 255, 255}, {100, 0, 0});
            rightCells[at] = coloredCell({255, 255, 255}, {0, 0, 100});
        }
        TerminalRow leftRows[2] = {
            {leftCells, 0, 0},
            {leftCells + 2, 1, 0},
        };
        TerminalRow rightRows[2] = {
            {rightCells, 0, 0},
            {rightCells + 2, 1, 0},
        };
        TerminalUpdate leftUpdate;
        leftUpdate.rows = leftRows;
        leftUpdate.rowCount = 2;
        leftUpdate.colors = &colors;
        TerminalUpdate rightUpdate;
        rightUpdate.rows = rightRows;
        rightUpdate.rowCount = 2;
        rightUpdate.colors = &colors;

        PaneFrame frames[2] = {
            {.update = &leftUpdate, .paneId = 11, .columns = 2, .rows = 2, .cellX = 0, .cellY = 0, .focused = true},
            {.update = &rightUpdate, .paneId = 22, .columns = 2, .rows = 2, .cellX = 3, .cellY = 0, .focused = false},
        };
        STD_INSIST(fixture.renderer->updatePanes(frames, 2));
        ReferenceImage image = fixture.renderer->image();
        STD_INSIST(pixel(image, 0, 0) == (Color{100, 0, 0}));
        STD_INSIST(pixel(image, 3, 0) == (Color{0, 0, 100}));

        // A different pane takes the left slot at the same rectangle
        // and reports only its second row. The first row must not
        // keep showing the previous pane's red; the right pane (same
        // identity, no update) keeps its retained blue.
        TerminalCell newLeftRow[2];
        newLeftRow[0] = coloredCell({255, 255, 255}, {0, 100, 0});
        newLeftRow[1] = coloredCell({255, 255, 255}, {0, 100, 0});
        TerminalRow newLeftRows[1] = {{newLeftRow, 1, 0}};
        TerminalUpdate newLeftUpdate;
        newLeftUpdate.rows = newLeftRows;
        newLeftUpdate.rowCount = 1;
        newLeftUpdate.colors = &colors;
        PaneFrame next[2] = {
            {.update = &newLeftUpdate, .paneId = 33, .columns = 2, .rows = 2, .cellX = 0, .cellY = 0, .focused = true},
            {.update = nullptr, .paneId = 22, .columns = 2, .rows = 2, .cellX = 3, .cellY = 0, .focused = false},
        };
        STD_INSIST(fixture.renderer->updatePanes(next, 2));
        image = fixture.renderer->image();
        STD_INSIST(pixel(image, 0, 0) != (Color{100, 0, 0}));
        STD_INSIST(pixel(image, 0, 1) == (Color{0, 100, 0}));
        STD_INSIST(pixel(image, 3, 0) == (Color{0, 0, 100}));

        // Another new pane in the same slot, this time with no update
        // at all: the slot blanks outright instead of presenting the
        // previous pane's green row.
        PaneFrame idle[2] = {
            {.update = nullptr, .paneId = 44, .columns = 2, .rows = 2, .cellX = 0, .cellY = 0, .focused = true},
            {.update = nullptr, .paneId = 22, .columns = 2, .rows = 2, .cellX = 3, .cellY = 0, .focused = false},
        };
        STD_INSIST(fixture.renderer->updatePanes(idle, 2));
        image = fixture.renderer->image();
        STD_INSIST(pixel(image, 0, 1) != (Color{0, 100, 0}));
        STD_INSIST(pixel(image, 3, 0) == (Color{0, 0, 100}));
    }
    STD_TEST(PaneSeparatorJunctionDrawsCross) {
        // Four panes around one crossing: the junction cell (2,2) has
        // separator cells on all four orthogonal sides, so deriving
        // the strokes from neighbouring covered cells painted it as
        // plain padding - a one-cell black gap where the vertical and
        // horizontal dividers meet. The strokes come from pane edges.
        auto pool = ObjPool::fromMemory();
        Composer& composer = *pool->make<Composer>(pool.mutPtr());
        FakeFontpack fonts;
        configure(composer, fonts, 5, 5, 1, 1);
        ReferenceFixture fixture(composer);
        TerminalColors colors;
        colors.defaultForeground = {255, 255, 255};
        colors.defaultBackground = {0, 0, 0};
        colors.palette[8] = {120, 120, 120};

        TerminalCell cells[4];
        TerminalRow rows[2] = {
            {cells, 0, 0},
            {cells + 2, 1, 0},
        };
        for (size_t at = 0; at < 4; ++at) {
            cells[at] = coloredCell({255, 255, 255}, {100, 0, 0});
        }
        TerminalUpdate updates[4];
        for (size_t at = 0; at < 4; ++at) {
            updates[at].rows = rows;
            updates[at].rowCount = 2;
            updates[at].colors = &colors;
        }
        PaneFrame frames[4] = {
            {.update = &updates[0], .columns = 2, .rows = 2, .cellX = 0, .cellY = 0, .focused = false},
            {.update = &updates[1], .columns = 2, .rows = 2, .cellX = 3, .cellY = 0, .focused = false},
            {.update = &updates[2], .columns = 2, .rows = 2, .cellX = 0, .cellY = 3, .focused = false},
            {.update = &updates[3], .columns = 2, .rows = 2, .cellX = 3, .cellY = 3, .focused = true},
        };
        STD_INSIST(fixture.renderer->updatePanes(frames, 4));
        ReferenceImage image = fixture.renderer->image();
        // The junction carries the cross in the focused blend: it
        // touches the focused (bottom-right) pane diagonally.
        STD_INSIST(pixel(image, 2, 2) == (Color{170, 170, 170}));
        // Straight runs beside unfocused panes keep the dim blend.
        STD_INSIST(pixel(image, 2, 0) == (Color{85, 85, 85}));
        STD_INSIST(pixel(image, 0, 2) == (Color{85, 85, 85}));
        // Runs beside the focused pane take the bright blend.
        STD_INSIST(pixel(image, 4, 2) == (Color{170, 170, 170}));
        STD_INSIST(pixel(image, 2, 4) == (Color{170, 170, 170}));
    }
}
