/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#include "window_ui.h"

#ifdef HAVE_WAYLAND_UI
    #include <std/mem/obj_pool.h>
    #include "composer.h"
    #include "configuration.h"
    #include "session.h"
    #include <lib/vterm/listener.h>
    #include <plt/input.h>
    #include <plt/platform.h>
    #include <plt/poller.h>
    #include <plt/window.h>
    #include <gtk/gtk.h>
    #include <wayland-client.h>
    #include <sys/mman.h>
    #include <unistd.h>
    #include <math.h>

using stl::StringView;

namespace {
    static char* text(StringView v) {
        return v.length() ? g_strndup((const char*)v.data(), v.length()) : g_strdup("");
    }

    static double tabStep(bool vertical, int span, size_t count) {
        return fmin(vertical ? 28. : 220., MAX(1, span - 28) / (double)count);
    }


    static void source(cairo_t* cr, Color c, double alpha = 1) {
        cairo_set_source_rgba(cr, c.red / 255., c.green / 255., c.blue / 255., alpha);
    }

    static void label(cairo_t* cr, const char* value, int x, int y, int w, int h, Color color) {
        if (w <= 0) {
            return;
        }
        auto* layout = pango_cairo_create_layout(cr);
        auto* font = pango_font_description_from_string("Sans 10");
        pango_layout_set_font_description(layout, font);
        pango_font_description_free(font);
        char* valid = g_utf8_make_valid(value, -1);
        pango_layout_set_text(layout, valid, -1);
        g_free(valid);
        pango_layout_set_single_paragraph_mode(layout, TRUE);
        pango_layout_set_width(layout, w * PANGO_SCALE);
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        int height;
        pango_layout_get_pixel_size(layout, nullptr, &height);
        cairo_move_to(cr, x, y + (h - height) / 2);
        source(cr, color);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
    }

    // Each child surface is input-transparent. The parent's pointer coordinates
    // and the tab hit boxes therefore stay in the same coordinate system.
    struct Layer {
        wl_surface* surface = nullptr;
        wl_subsurface* child = nullptr;

        void reset() {
            if (child) {
                wl_subsurface_destroy(child);
            }
            if (surface) {
                wl_surface_destroy(surface);
            }
            child = nullptr;
            surface = nullptr;
        }

        template <typename Draw>
        void paint(wl_compositor* compositor, wl_subcompositor* sub, wl_shm* shm, wl_surface* parent, int scale, int x, int y, int w, int h, Draw draw) {
            if (w <= 0 || h <= 0 || (long long)w * h * scale * scale > 16000000) {
                reset();
                return;
            }
            const int size = 4 * w * h * scale * scale;
            int fd = memfd_create("terminal-chrome", MFD_CLOEXEC);
            if (fd < 0) {
                return;
            }
            if (ftruncate(fd, size)) {
                close(fd);
                return;
            }
            void* data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (data == MAP_FAILED) {
                close(fd);
                return;
            }
            auto* pool = wl_shm_create_pool(shm, fd, size);
            close(fd);
            auto* buffer = wl_shm_pool_create_buffer(pool, 0, w * scale, h * scale, 4 * w * scale, WL_SHM_FORMAT_ARGB8888);
            wl_shm_pool_destroy(pool);
            auto* image = cairo_image_surface_create_for_data((unsigned char*)data, CAIRO_FORMAT_ARGB32, w * scale, h * scale, 4 * w * scale);
            auto* cr = cairo_create(image);
            cairo_scale(cr, scale, scale);
            draw(cr);
            cairo_destroy(cr);
            cairo_surface_destroy(image);
            munmap(data, size);
            if (!surface) {
                surface = wl_compositor_create_surface(compositor);
                child = wl_subcompositor_get_subsurface(sub, surface, parent);
                wl_subsurface_set_desync(child);
                auto* empty = wl_compositor_create_region(compositor);
                wl_surface_set_input_region(surface, empty);
                wl_region_destroy(empty);
            }
            wl_subsurface_set_position(child, x, y);
            wl_surface_set_buffer_scale(surface, scale);
            wl_surface_attach(surface, buffer, 0, 0);
            wl_surface_damage(surface, 0, 0, w, h);
            wl_surface_commit(surface);
            wl_buffer_destroy(buffer);
        }
    };
}

struct WaylandUi final: WindowUi, plt::TimerCallback {
    bool pointerButton(const plt::PointerButtonInput&) override;
    void stop() override;
    Composer& c;
    wl_surface* parent;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_subcompositor* sub = nullptr;
    Layer layers[6];
    bool dirty = true, swallowed = false;
    int x = 0, y = 0, w = 0, h = 0;
    bool vertical = false;

    struct Change final: Listener {
        WaylandUi& ui;

        explicit Change(WaylandUi& u)
            : ui(u) {
        }

        void onListen(void*) override {
            ui.dirty = true;
        }
    } layout{*this}, sessions{*this}, config{*this};

    explicit WaylandUi(Composer& composer)
        : c(composer) {
    }

    void ready() override;
    void draw();
};

void WaylandUi::draw() {
    auto& opts = *c.opts;
    auto& tabs = *c.sessions;
    const bool multi = tabs.count() > 1;
    const auto edge = opts.tabPosition;
    vertical = edge == TabPosition::Left || edge == TabPosition::Right;
    const float factor = c.contentScale;
    const int scale = CLAMP((int)ceil(factor), 1, 4);
    const int width = lround(c.layout.pixelWidth / factor), height = lround(c.layout.pixelHeight / factor);
    const int status = 0;
    const int thick = multi ? vertical ? MIN(160, width / 3) : 28 : 0;
    c.setTabStrip(edge, thick, status);
    const Color bg = opts.vt.bg, fg = opts.vt.fg;
    auto paint = [&](int n, int left, int top, int dx, int dy, auto fn) {
        layers[n].paint(compositor, sub, shm, parent, scale, left, top, dx, dy, fn);
    };
    x = edge == TabPosition::Right ? width - thick : 0;
    y = edge == TabPosition::Bottom ? height - status - thick : 0;
    w = vertical ? thick : width;
    h = vertical ? height - status : thick;
    if (!multi) {
        layers[0].reset();
    } else {
        paint(0, x, y, w, h, [&](cairo_t* cr) {
            source(cr, bg);
            cairo_paint(cr);
            const int span = vertical ? h : w;
            const double step = tabStep(vertical, span, tabs.count());
            for (size_t i = 0; i < tabs.count(); ++i) {
                const int left = vertical ? 0 : floor(i * step), top = vertical ? floor(i * step) : 0;
                const int dx = vertical ? w : floor((i + 1) * step) - left, dy = vertical ? floor((i + 1) * step) - top : h;
                if (dx <= 0 || dy <= 0) {
                    continue;
                }
                cairo_save(cr);
                cairo_rectangle(cr, left, top, dx, dy);
                cairo_clip(cr);
                source(cr, fg, tabs.activeIndex() == i ? .19 : .05);
                cairo_paint(cr);
                int pos = left + 7;
                g_autofree char* name = text(tabs.title(i));
                label(cr, !*name ? "Terminal" : name, pos, top, left + dx - pos - 5, dy, fg);
                cairo_restore(cr);
            }
            const int end = floor(step * tabs.count());
            label(cr, "+", vertical ? 8 : end + 7, vertical ? end : 0, 20, 28, fg);
        });
    }
    c.window->requestFrame();
}

bool WaylandUi::pointerButton(const plt::PointerButtonInput& in) {
    auto& ui = *this;
    if (!in.pressed) {
        bool consumed = ui.swallowed;
        ui.swallowed = false;
        return consumed;
    }
    const int x = in.pixelX / c.contentScale - ui.x, y = in.pixelY / c.contentScale - ui.y;
    auto& tabs = *c.sessions;
    if (tabs.count() < 2 || x < 0 || y < 0 || x >= ui.w || y >= ui.h) {
        return false;
    }
    ui.swallowed = true;
    const int span = ui.vertical ? ui.h : ui.w;
    const double step = tabStep(ui.vertical, span, tabs.count());
    const int at = ui.vertical ? y : x;
    size_t i = 0;
    while (i < tabs.count() && at >= floor((i + 1) * step)) {
        ++i;
    }
    if (i == tabs.count()) {
        if (at < floor(i * step) + 28 && in.button == plt::PointerButton::Primary) {
            c.publishAction(c.newTabListeners);
        }
    } else if (in.button == plt::PointerButton::Middle) {
        tabs.close(i);
    } else if (in.button == plt::PointerButton::Primary) {
        tabs.activate(i);
    }
    return true;
}

void WaylandUi::ready() {
    for (int i = 0; i < 16 && g_main_context_pending(nullptr); ++i) {
        g_main_context_iteration(nullptr, FALSE);
    }
    if (dirty && c.sessions && c.sessions->count() && sub && compositor && shm) {
        dirty = false;
        draw();
    }
    c.platform->poller()->timeout(100000, *this);
}

void createWindowUi(stl::ObjPool& owner, Composer& c) {
    const auto context = c.window->renderContext();
    if (context.backend != plt::RenderBackend::Wayland) {
        return;
    }
    auto& ui = *owner.make<WaylandUi>(c);
    c.windowUi = &ui;
    ui.parent = (wl_surface*)context.window;
    auto* display = (wl_display*)context.connection;
    auto* registry = wl_display_get_registry(display);
    static const wl_registry_listener listener = {[](void* data, wl_registry* r, uint32_t id, const char* name, uint32_t version) {
        auto& ui = *(WaylandUi*)data;
        if (!strcmp(name, "wl_compositor") && version >= 3) {
            ui.compositor = (wl_compositor*)wl_registry_bind(r, id, &wl_compositor_interface, 3);
        }
        if (!strcmp(name, "wl_subcompositor")) {
            ui.sub = (wl_subcompositor*)wl_registry_bind(r, id, &wl_subcompositor_interface, 1);
        }
        if (!strcmp(name, "wl_shm")) {
            ui.shm = (wl_shm*)wl_registry_bind(r, id, &wl_shm_interface, 1);
        }
    }, [](void*, wl_registry*, uint32_t) {}};
    wl_registry_add_listener(registry, &listener, &ui);
    wl_display_roundtrip(display);
    wl_registry_destroy(registry);
    c.sessionsChangedListeners.pushBack(&ui.sessions);
    c.layoutChangedListeners.pushBack(&ui.layout);
    c.configChangedListeners.pushBack(&ui.config);
    c.platform->poller()->timeout(0, ui);
}

void WaylandUi::stop() {
    auto* ui = this;
    c.platform->poller()->cancel(*ui);
    for (auto& layer : ui->layers) {
        layer.reset();
    }
    if (ui->sub) {
        wl_subcompositor_destroy(ui->sub);
    }
    if (ui->shm) {
        wl_shm_destroy(ui->shm);
    }
    if (ui->compositor) {
        wl_compositor_destroy(ui->compositor);
    }
    c.windowUi = nullptr;
}
#elif !defined(__APPLE__)
void createWindowUi(stl::ObjPool&, Composer&) {
}
#endif
