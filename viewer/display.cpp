#include "display.hpp"
#include "connection.hpp"
#include "../common/wire.hpp"
#include "../xdg-shell-client.h"

#include <wayland-client.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <zlib.h>

#include <vector>
#include <unordered_map>
#include <iostream>

// ---------------------------------------------------------------------------
// Per-surface state in the viewer
// ---------------------------------------------------------------------------
struct ViewerSurface {
    uint32_t id;
    uint32_t width;
    uint32_t height;
    uint32_t format;

    // Wayland client objects for rendering
    struct wl_surface  *wl_surf;
    struct xdg_surface *xdg_surf;
    struct xdg_toplevel *toplevel;
    struct wl_shm_pool *shm_pool;
    struct wl_buffer   *buffer;
    void               *shm_data;
    size_t              shm_size;
    int                 shm_fd;

    bool configured;
    bool needs_resize; // true when width/height changed
};

// ViewerDisplayImpl is defined in display_impl.hpp
#include "display_impl.hpp"

// ---------------------------------------------------------------------------
// xdg_wm_base listener
// ---------------------------------------------------------------------------
static void wm_base_ping(void *, struct xdg_wm_base *base, uint32_t serial)
{
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_base_listener = { .ping = wm_base_ping };

// ---------------------------------------------------------------------------
// xdg_surface configure listener
// ---------------------------------------------------------------------------
static void xdg_surf_configure(void *data, struct xdg_surface *surf, uint32_t serial)
{
    auto *vs = (ViewerSurface *)data;
    vs->configured = true;
    xdg_surface_ack_configure(surf, serial);
}
static const struct xdg_surface_listener xdg_surf_listener = {
    .configure = xdg_surf_configure,
};

// ---------------------------------------------------------------------------
// xdg_toplevel listeners (minimal)
// ---------------------------------------------------------------------------
static void toplevel_configure(void *, struct xdg_toplevel *,
                                int32_t, int32_t, struct wl_array *) {}
static void toplevel_close(void *data, struct xdg_toplevel *)
{
    auto *impl = (ViewerDisplayImpl *)data;
    impl->running = false;
}
static void toplevel_configure_bounds(void *, struct xdg_toplevel *,
                                       int32_t, int32_t) {}
static void toplevel_wm_capabilities(void *, struct xdg_toplevel *,
                                      struct wl_array *) {}
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure        = toplevel_configure,
    .close            = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities  = toplevel_wm_capabilities,
};

// ---------------------------------------------------------------------------
// Registry listener
// ---------------------------------------------------------------------------
static void registry_global(void *data, struct wl_registry *reg,
                              uint32_t name, const char *iface, uint32_t version)
{
    auto *impl = (ViewerDisplayImpl *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        impl->compositor = (wl_compositor *)wl_registry_bind(
            reg, name, &wl_compositor_interface, version < 5 ? version : 5);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        impl->shm = (wl_shm *)wl_registry_bind(
            reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        impl->wm_base = (xdg_wm_base *)wl_registry_bind(
            reg, name, &xdg_wm_base_interface, version < 6 ? version : 6);
        xdg_wm_base_add_listener(impl->wm_base, &wm_base_listener, nullptr);
    }
}
static void registry_global_remove(void *, struct wl_registry *, uint32_t) {}
static const struct wl_registry_listener registry_listener = {
    .global        = registry_global,
    .global_remove = registry_global_remove,
};

// ---------------------------------------------------------------------------
// SHM buffer helpers
// ---------------------------------------------------------------------------
static bool vs_alloc_shm(ViewerDisplayImpl *impl, ViewerSurface *vs,
                          uint32_t w, uint32_t h)
{
    if (vs->shm_pool) {
        wl_shm_pool_destroy(vs->shm_pool);
        vs->shm_pool = nullptr;
    }
    if (vs->buffer) {
        wl_buffer_destroy(vs->buffer);
        vs->buffer = nullptr;
    }
    if (vs->shm_data) {
        munmap(vs->shm_data, vs->shm_size);
        vs->shm_data = nullptr;
    }
    if (vs->shm_fd >= 0) {
        close(vs->shm_fd);
        vs->shm_fd = -1;
    }

    vs->shm_size = w * h * 4;
    vs->shm_fd   = memfd_create("xwm-viewer-buf", MFD_CLOEXEC);
    if (vs->shm_fd < 0) return false;
    if (ftruncate(vs->shm_fd, (off_t)vs->shm_size) < 0) return false;

    vs->shm_data = mmap(nullptr, vs->shm_size, PROT_READ | PROT_WRITE,
                        MAP_SHARED, vs->shm_fd, 0);
    if (vs->shm_data == MAP_FAILED) { vs->shm_data = nullptr; return false; }

    vs->shm_pool = wl_shm_create_pool(impl->shm, vs->shm_fd, (int32_t)vs->shm_size);
    vs->buffer   = wl_shm_pool_create_buffer(vs->shm_pool, 0, (int32_t)w, (int32_t)h,
                       (int32_t)(w * 4), WL_SHM_FORMAT_ARGB8888);
    vs->width  = w;
    vs->height = h;
    return true;
}

// ---------------------------------------------------------------------------
// Create a viewer window for a new surface
// ---------------------------------------------------------------------------
static ViewerSurface *vs_create(ViewerDisplayImpl *impl,
                                 const xwm_surface_new &sn)
{
    auto *vs    = new ViewerSurface{};
    vs->id      = sn.surface_id;
    vs->format  = sn.format;
    vs->shm_fd  = -1;
    vs->configured = false;

    vs->wl_surf  = wl_compositor_create_surface(impl->compositor);
    vs->xdg_surf = xdg_wm_base_get_xdg_surface(impl->wm_base, vs->wl_surf);
    xdg_surface_add_listener(vs->xdg_surf, &xdg_surf_listener, vs);

    vs->toplevel = xdg_surface_get_toplevel(vs->xdg_surf);
    xdg_toplevel_add_listener(vs->toplevel, &toplevel_listener, impl);
    xdg_toplevel_set_title(vs->toplevel, "xw-view");

    wl_surface_commit(vs->wl_surf);
    wl_display_roundtrip(impl->display); // wait for configure

    if (!vs_alloc_shm(impl, vs, sn.width, sn.height)) {
        std::cerr << "xw-view: shm alloc failed\n";
        delete vs;
        return nullptr;
    }

    impl->wl_to_xwm_id[vs->wl_surf] = vs->id;
    return vs;
}

static void vs_destroy(ViewerSurface *vs)
{
    if (vs->buffer)   wl_buffer_destroy(vs->buffer);
    if (vs->shm_pool) wl_shm_pool_destroy(vs->shm_pool);
    if (vs->shm_data) munmap(vs->shm_data, vs->shm_size);
    if (vs->shm_fd >= 0) close(vs->shm_fd);
    if (vs->toplevel) xdg_toplevel_destroy(vs->toplevel);
    if (vs->xdg_surf) xdg_surface_destroy(vs->xdg_surf);
    if (vs->wl_surf)  wl_surface_destroy(vs->wl_surf);
    delete vs;
}

// ---------------------------------------------------------------------------
// Render a received frame into the viewer window
// ---------------------------------------------------------------------------
static void vs_render_frame(ViewerDisplayImpl *impl, ViewerSurface *vs,
                             const xwm_frame &fr, const uint8_t *pixels)
{
    // Resize SHM buffer if needed
    if (fr.width != vs->width || fr.height != vs->height) {
        if (!vs_alloc_shm(impl, vs, fr.width, fr.height)) return;
    }

    memcpy(vs->shm_data, pixels, fr.pixel_data_bytes < vs->shm_size
                                 ? fr.pixel_data_bytes : vs->shm_size);

    wl_surface_attach(vs->wl_surf, vs->buffer, 0, 0);
    wl_surface_damage_buffer(vs->wl_surf, 0, 0, (int32_t)vs->width, (int32_t)vs->height);
    wl_surface_commit(vs->wl_surf);
    wl_display_flush(impl->display);
}

// ---------------------------------------------------------------------------
// Cursor management
// ---------------------------------------------------------------------------
static void vs_update_cursor(ViewerDisplayImpl *impl, const xwm_cursor &hdr,
                              const uint8_t *pixels)
{
    if (!impl->pointer) return;

    if (hdr.width == 0 || hdr.height == 0) {
        wl_pointer_set_cursor(impl->pointer, impl->pointer_serial, nullptr, 0, 0);
        return;
    }

    if (!impl->cursor_surf)
        impl->cursor_surf = wl_compositor_create_surface(impl->compositor);

    size_t size = hdr.width * hdr.height * 4;
    if (size > impl->cursor_size) {
        if (impl->cursor_buf)  wl_buffer_destroy(impl->cursor_buf);
        if (impl->cursor_shm)  munmap(impl->cursor_shm, impl->cursor_size);
        if (impl->cursor_fd >= 0) close(impl->cursor_fd);

        impl->cursor_size = size;
        impl->cursor_fd   = memfd_create("xwm-cursor", MFD_CLOEXEC);
        ftruncate(impl->cursor_fd, (off_t)size);
        impl->cursor_shm  = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, impl->cursor_fd, 0);

        struct wl_shm_pool *pool = wl_shm_create_pool(impl->shm, impl->cursor_fd, (int32_t)size);
        impl->cursor_buf = wl_shm_pool_create_buffer(pool, 0, (int32_t)hdr.width, (int32_t)hdr.height,
                                                      (int32_t)hdr.width * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
    }

    memcpy(impl->cursor_shm, pixels, size);
    wl_surface_attach(impl->cursor_surf, impl->cursor_buf, 0, 0);
    wl_surface_damage_buffer(impl->cursor_surf, 0, 0, (int32_t)hdr.width, (int32_t)hdr.height);
    wl_surface_commit(impl->cursor_surf);

    wl_pointer_set_cursor(impl->pointer, impl->pointer_serial,
                           impl->cursor_surf, hdr.hotspot_x, hdr.hotspot_y);
}

// ---------------------------------------------------------------------------
// ViewerDisplay public API
// ---------------------------------------------------------------------------
ViewerDisplay::ViewerDisplay() : impl_(new ViewerDisplayImpl{}) {}

ViewerDisplay::~ViewerDisplay()
{
    for (auto &[id, vs] : impl_->surfaces)
        vs_destroy(vs);

    if (impl_->cursor_buf)  wl_buffer_destroy(impl_->cursor_buf);
    if (impl_->cursor_shm)  munmap(impl_->cursor_shm, impl_->cursor_size);
    if (impl_->cursor_fd >= 0) close(impl_->cursor_fd);
    if (impl_->cursor_surf) wl_surface_destroy(impl_->cursor_surf);

    if (impl_->wm_base)   xdg_wm_base_destroy(impl_->wm_base);
    if (impl_->shm)       wl_shm_destroy(impl_->shm);
    if (impl_->compositor) wl_compositor_destroy(impl_->compositor);
    if (impl_->registry)  wl_registry_destroy(impl_->registry);
    if (impl_->display)   wl_display_disconnect(impl_->display);
    delete impl_;
}

bool ViewerDisplay::init()
{
    impl_->display = wl_display_connect(nullptr);
    if (!impl_->display) {
        std::cerr << "xw-view: cannot connect to Wayland display\n";
        return false;
    }

    impl_->registry = wl_display_get_registry(impl_->display);
    wl_registry_add_listener(impl_->registry, &registry_listener, impl_);
    wl_display_roundtrip(impl_->display);
    wl_display_roundtrip(impl_->display);

    if (!impl_->compositor || !impl_->shm || !impl_->wm_base) {
        std::cerr << "xw-view: missing required Wayland globals\n";
        return false;
    }
    impl_->running = true;
    return true;
}

void ViewerDisplay::run(ViewerConnection &conn)
{
    int wl_fd  = wl_display_get_fd(impl_->display);
    int srv_fd = conn.fd();

    while (impl_->running) {
        wl_display_flush(impl_->display);

        struct pollfd fds[2] = {
            { srv_fd, POLLIN, 0 },
            { wl_fd,  POLLIN, 0 },
        };
        int r = poll(fds, 2, 100);
        if (r < 0) break;

        // Dispatch Wayland events (compositor side)
        if (fds[1].revents & POLLIN)
            wl_display_dispatch(impl_->display);

        // Dispatch server messages
        if (!(fds[0].revents & POLLIN)) continue;

        xwm_msg_header hdr;
        if (!conn.recv_exact(&hdr, sizeof(hdr))) {
            std::cout << "xw-view: server disconnected\n";
            break;
        }

        std::vector<uint8_t> payload(hdr.payload_length);
        if (hdr.payload_length > 0) {
            if (!conn.recv_exact(payload.data(), hdr.payload_length)) break;
        }

        switch ((xwm_msg_type)hdr.msg_type) {
        case XWM_MSG_HELLO: {
            auto *h = (const xwm_hello *)payload.data();
            std::cout << "xw-view: connected to session '" << h->session_name << "'\n";
            break;
        }
        case XWM_MSG_SURFACE_NEW: {
            auto *sn = (const xwm_surface_new *)payload.data();
            std::cout << "xw-view: new surface id=" << sn->surface_id
                      << " " << sn->width << "x" << sn->height << "\n";
            auto *vs = vs_create(impl_, *sn);
            if (vs) impl_->surfaces[sn->surface_id] = vs;
            break;
        }
        case XWM_MSG_SURFACE_DEL: {
            auto *sd = (const xwm_surface_del *)payload.data();
            auto it = impl_->surfaces.find(sd->surface_id);
            if (it != impl_->surfaces.end()) {
                impl_->wl_to_xwm_id.erase(it->second->wl_surf);
                vs_destroy(it->second);
                impl_->surfaces.erase(it);
            }
            break;
        }
        case XWM_MSG_FRAME: {
            if (payload.size() < sizeof(xwm_frame)) break;
            auto *fr = (const xwm_frame *)payload.data();
            const uint8_t *pixels = payload.data() + sizeof(xwm_frame);
            std::vector<uint8_t> decompressed;

            if (fr->encoding == XWM_ENC_ZLIB) {
                // Decompress zlib payload
                uLongf expected = fr->width * fr->height * 4;
                decompressed.resize(expected);
                uLongf got = expected;
                if (uncompress(decompressed.data(), &got, pixels,
                               (uLong)fr->pixel_data_bytes) != Z_OK) {
                    std::cerr << "xw-view: zlib decompress failed\n";
                    break;
                }
                pixels = decompressed.data();
            }

            auto it = impl_->surfaces.find(fr->surface_id);
            if (it == impl_->surfaces.end()) {
                xwm_surface_new sn{ fr->surface_id, fr->width, fr->height, fr->format };
                auto *vs = vs_create(impl_, sn);
                if (vs) {
                    impl_->surfaces[fr->surface_id] = vs;
                    vs_render_frame(impl_, vs, *fr, pixels);
                }
            } else {
                vs_render_frame(impl_, it->second, *fr, pixels);
            }
            break;
        }
        case XWM_MSG_SURFACE_TITLE: {
            if (payload.size() < sizeof(xwm_surface_title)) break;
            auto *st = (const xwm_surface_title *)payload.data();
            auto it = impl_->surfaces.find(st->surface_id);
            if (it != impl_->surfaces.end()) {
                xdg_toplevel_set_title(it->second->toplevel, st->title);
                wl_display_flush(impl_->display);
            }
            break;
        }
        case XWM_MSG_CURSOR: {
            if (payload.size() < sizeof(xwm_cursor)) break;
            auto *hdr = (const xwm_cursor *)payload.data();
            const uint8_t *pixels = payload.data() + sizeof(xwm_cursor);
            vs_update_cursor(impl_, *hdr, pixels);
            break;
        }
        default:
            break;
        }
    }
}
