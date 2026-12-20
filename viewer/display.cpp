#include "display.hpp"
#include "../common/log.hpp"
#include "connection.hpp"
#include "display_impl.hpp"
#include "input.hpp"
#include "picker.hpp"
#include "../common/wire.hpp"
#include "../xdg-shell-client.h"
#include "../cursor-shape-v1-client.h"
#include "../primary-selection-unstable-v1-client.h"
#include "../viewporter-client.h"
#include "../fractional-scale-v1-client.h"
#include "../xdg-decoration-unstable-v1-client.h"

#include <wayland-client.h>
#include <wayland-cursor.h>
#include <glib-unix.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <zlib.h>

#include <algorithm>
#include <string>

#include <vector>
#include <unordered_map>
#include <iostream>

// ---------------------------------------------------------------------------
// xdg_wm_base listener
// ---------------------------------------------------------------------------
static void wm_base_ping(void *, struct xdg_wm_base *base, uint32_t serial)
{
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_base_listener = {.ping = wm_base_ping};

// ---------------------------------------------------------------------------
// xdg_surface configure listener
// ---------------------------------------------------------------------------
// The states as the server takes them: all of them from protocol 18,
// before that the one that matters most.
static uint32_t configure_state_for(const ViewerDisplayImpl *impl, uint32_t bits)
{
    if (impl->protocol_version >= 18) return bits;
    for (uint32_t s : {XDG_TOPLEVEL_STATE_FULLSCREEN, XDG_TOPLEVEL_STATE_MAXIMIZED,
                       XDG_TOPLEVEL_STATE_RESIZING, XDG_TOPLEVEL_STATE_ACTIVATED})
        if (bits & xwm_configure_state_bit(s)) return s;
    return 0;
}

static void xdg_surf_configure(void *data, struct xdg_surface *surf, uint32_t serial)
{
    auto *vs = (ViewerSurface *)data;
    if (vs->hidden || surf != vs->xdg_surf) return;
    xdg_surface_ack_configure(surf, serial);
    vs->configure_serial = serial;
    if (vs->has_pending_config && vs->impl->conn) {
        xwm_surface_configure cfg{};
        cfg.surface_id = vs->id;
        cfg.width      = vs->pending_config_width;
        cfg.height     = vs->pending_config_height;
        cfg.state      = configure_state_for(vs->impl, vs->pending_config_state);
        vs->impl->conn->enqueue(XWM_MSG_SURFACE_CONFIGURE, &cfg, sizeof(cfg));
        vs->has_pending_config = false;
    }

    // A role's first configure unlocks the latest complete image. Later
    // configures only forward state, leaving repainting to incoming frames.
    if (vs->configured) return;
    vs->configured = true;
    auto fb        = vs->impl->framebuffers.find(vs->id);
    if (fb != vs->impl->framebuffers.end() && !fb->second.pixels.empty())
        vs_render_frame(vs->impl, vs, fb->second, {});
}
static const struct xdg_surface_listener xdg_surf_listener = {
    .configure = xdg_surf_configure,
};

// ---------------------------------------------------------------------------
// xdg_toplevel listeners (minimal)
// ---------------------------------------------------------------------------
static void toplevel_configure(void *data, struct xdg_toplevel *, int32_t width, int32_t height,
                               struct wl_array *states)
{
    auto *vs                  = (ViewerSurface *)data;
    vs->pending_config_width  = width < 0 ? 0 : (uint32_t)width;
    vs->pending_config_height = height < 0 ? 0 : (uint32_t)height;
    vs->pending_config_state  = 0;
    if (states) {
        uint32_t *state = (uint32_t *)states->data;
        for (size_t i = 0; i + sizeof(uint32_t) <= states->size; i += sizeof(uint32_t)) {
            vs->pending_config_state |= xwm_configure_state_bit(state[i / sizeof(uint32_t)]);
        }
    }
    vs->has_pending_config = true;
}
static void toplevel_close(void *data, struct xdg_toplevel *)
{
    auto *vs = (ViewerSurface *)data;
    if (!vs || !vs->impl) return;
    if (vs->impl->main_loop)
        g_main_loop_quit(vs->impl->main_loop);
    else
        vs->impl->running = false;
}
static void toplevel_configure_bounds(void *, struct xdg_toplevel *, int32_t, int32_t) {}
static void toplevel_wm_capabilities(void *, struct xdg_toplevel *, struct wl_array *) {}
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure        = toplevel_configure,
    .close            = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities  = toplevel_wm_capabilities,
};

// ---------------------------------------------------------------------------
// Real outputs: tell the server about the one our windows are on
// ---------------------------------------------------------------------------
void display_report_output(ViewerDisplayImpl *impl)
{
    ViewerOutput *o = impl->current_output;
    if (!o) {
        for (auto *cand : impl->outputs)
            if (cand->done && cand->width > 0) {
                o = cand;
                break;
            }
    }
    if (!o || !o->done || o->width <= 0 || o->height <= 0 || !impl->conn) return;

    xwm_viewer_output msg{};
    msg.width          = o->width;
    msg.height         = o->height;
    msg.refresh_mhz    = o->refresh_mhz;
    msg.scale          = std::max(o->scale, 1);
    msg.phys_width_mm  = o->phys_width_mm;
    msg.phys_height_mm = o->phys_height_mm;
    strncpy(msg.make, o->make.c_str(), sizeof(msg.make) - 1);
    strncpy(msg.model, o->model.c_str(), sizeof(msg.model) - 1);
    // The fractional scale (protocol 17; an older server ignores it)
    xwm_viewer_output_fractional frac{impl->fractional_scale120 ? impl->fractional_scale120
                                                                : (uint32_t)msg.scale * 120};
    if (impl->output_sent && memcmp(&msg, &impl->last_output_sent, sizeof(msg)) == 0 &&
        frac.scale120 == impl->last_fractional_sent.scale120)
        return;
    impl->last_output_sent     = msg;
    impl->last_fractional_sent = frac;
    impl->output_sent          = true;
    uint8_t buf[sizeof(msg) + sizeof(frac)];
    memcpy(buf, &msg, sizeof(msg));
    memcpy(buf + sizeof(msg), &frac, sizeof(frac));
    impl->conn->enqueue(XWM_MSG_VIEWER_OUTPUT, buf, sizeof(buf));
    XWM_LOG_INFO << "xw-view: reporting output " << msg.width << "x" << msg.height << " scale "
                 << msg.scale << " (" << frac.scale120 << "/120)\n";
}

static void output_geometry(void *data, struct wl_output *, int32_t, int32_t, int32_t pw,
                            int32_t ph, int32_t, const char *make, const char *model, int32_t)
{
    auto *o           = (ViewerOutput *)data;
    o->phys_width_mm  = pw;
    o->phys_height_mm = ph;
    o->make           = make ? make : "";
    o->model          = model ? model : "";
}
static void output_mode(void *data, struct wl_output *, uint32_t flags, int32_t w, int32_t h,
                        int32_t refresh)
{
    auto *o = (ViewerOutput *)data;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    o->width       = w;
    o->height      = h;
    o->refresh_mhz = refresh;
    // Version 1 has no done event (or scale): the current mode is all we get.
    if (wl_output_get_version(o->output) < WL_OUTPUT_DONE_SINCE_VERSION) {
        o->done = true;
        if (!o->impl->current_output || o->impl->current_output == o)
            display_report_output(o->impl);
    }
}
static void output_done(void *data, struct wl_output *)
{
    auto *o = (ViewerOutput *)data;
    o->done = true;
    // Report if it's the output we follow (or we don't follow one yet).
    if (!o->impl->current_output || o->impl->current_output == o) display_report_output(o->impl);
}
static void output_scale(void *data, struct wl_output *, int32_t factor)
{
    ((ViewerOutput *)data)->scale = factor;
}
static void output_name(void *, struct wl_output *, const char *) {}
static void output_description(void *, struct wl_output *, const char *) {}
static const struct wl_output_listener output_listener = {
    .geometry    = output_geometry,
    .mode        = output_mode,
    .done        = output_done,
    .scale       = output_scale,
    .name        = output_name,
    .description = output_description,
};

static ViewerOutput *find_output(ViewerDisplayImpl *impl, struct wl_output *wo)
{
    for (auto *o : impl->outputs)
        if (o->output == wo) return o;
    return nullptr;
}

static bool output_has_window(ViewerDisplayImpl *impl, const ViewerOutput *o)
{
    for (auto &[id, vs] : impl->surfaces) {
        if (vs->hidden) continue;
        for (auto *on : vs->on_outputs)
            if (on == o) return true;
    }
    return false;
}

// Called when windows leave outputs (or go away): if the output we follow
// no longer has any of our windows, follow one that does.  With no windows
// anywhere, keep following the last one.
static void reselect_output(ViewerDisplayImpl *impl)
{
    if (impl->current_output && output_has_window(impl, impl->current_output)) return;
    for (auto &[id, vs] : impl->surfaces) {
        if (vs->hidden || vs->on_outputs.empty()) continue;
        impl->current_output = vs->on_outputs.back();
        display_report_output(impl);
        return;
    }
}

// Viewer windows: follow the output they most recently entered.
static void vs_surface_enter(void *data, struct wl_surface *, struct wl_output *wo)
{
    auto *vs   = (ViewerSurface *)data;
    auto *impl = vs->impl;
    if (ViewerOutput *o = find_output(impl, wo)) {
        if (std::find(vs->on_outputs.begin(), vs->on_outputs.end(), o) == vs->on_outputs.end())
            vs->on_outputs.push_back(o);
        impl->current_output = o;
        display_report_output(impl);
    }
}
static void vs_surface_leave(void *data, struct wl_surface *, struct wl_output *wo)
{
    auto *vs   = (ViewerSurface *)data;
    auto *impl = vs->impl;
    if (ViewerOutput *o = find_output(impl, wo)) {
        vs->on_outputs.erase(std::remove(vs->on_outputs.begin(), vs->on_outputs.end(), o),
                             vs->on_outputs.end());
        reselect_output(impl);
    }
}
// The real compositor's preferred scale for a window: the session follows
// the latest (windows are normally all on the output the session follows).
static void vs_preferred_scale(void *data, wp_fractional_scale_v1 *, uint32_t scale120)
{
    auto *vs = (ViewerSurface *)data;
    if (scale120 < 120 || vs->impl->fractional_scale120 == scale120) return;
    vs->impl->fractional_scale120 = scale120;
    display_report_output(vs->impl);
}
static const wp_fractional_scale_v1_listener vs_fractional_listener = {vs_preferred_scale};

static const struct wl_surface_listener vs_surface_listener = {
    .enter                      = vs_surface_enter,
    .leave                      = vs_surface_leave,
    .preferred_buffer_scale     = nullptr,
    .preferred_buffer_transform = nullptr,
};

// ---------------------------------------------------------------------------
// Registry listener
// ---------------------------------------------------------------------------
static void registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface,
                            uint32_t version)
{
    auto *impl = (ViewerDisplayImpl *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        impl->compositor = (wl_compositor *)wl_registry_bind(reg, name, &wl_compositor_interface,
                                                             version < 5 ? version : 5);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        impl->shm = (wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        impl->wm_base = (xdg_wm_base *)wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                                        version < 6 ? version : 6);
        xdg_wm_base_add_listener(impl->wm_base, &wm_base_listener, nullptr);
    } else if (strcmp(iface, wl_subcompositor_interface.name) == 0) {
        impl->subcompositor =
            (wl_subcompositor *)wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        impl->data_device_manager = (wl_data_device_manager *)wl_registry_bind(
            reg, name, &wl_data_device_manager_interface, version < 3 ? version : 3);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        auto *o   = new ViewerOutput{};
        o->name   = name;
        o->impl   = impl;
        o->output = (wl_output *)wl_registry_bind(reg, name, &wl_output_interface,
                                                  version < 4 ? version : 4);
        wl_output_add_listener(o->output, &output_listener, o);
        impl->outputs.push_back(o);
    } else if (strcmp(iface, zwp_primary_selection_device_manager_v1_interface.name) == 0) {
        impl->psel_manager = (zwp_primary_selection_device_manager_v1 *)wl_registry_bind(
            reg, name, &zwp_primary_selection_device_manager_v1_interface, 1);
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        impl->fractional_mgr = (wp_fractional_scale_manager_v1 *)wl_registry_bind(
            reg, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
        impl->viewporter =
            (wp_viewporter *)wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    } else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
        impl->decoration_mgr = (zxdg_decoration_manager_v1 *)wl_registry_bind(
            reg, name, &zxdg_decoration_manager_v1_interface, 1);
    } else if (strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
        impl->cursor_shape_mgr = (wp_cursor_shape_manager_v1 *)wl_registry_bind(
            reg, name, &wp_cursor_shape_manager_v1_interface, 1);
    }
}
static void registry_global_remove(void *data, struct wl_registry *, uint32_t name)
{
    auto *impl = (ViewerDisplayImpl *)data;
    for (auto it = impl->outputs.begin(); it != impl->outputs.end(); ++it) {
        if ((*it)->name != name) continue;
        ViewerOutput *o = *it;
        impl->outputs.erase(it);
        for (auto &[id, vs] : impl->surfaces)
            vs->on_outputs.erase(std::remove(vs->on_outputs.begin(), vs->on_outputs.end(), o),
                                 vs->on_outputs.end());
        if (impl->current_output == o) {
            impl->current_output = nullptr;
            reselect_output(impl);
        }
        if (wl_output_get_version(o->output) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
            wl_output_release(o->output);
        else
            wl_output_destroy(o->output);
        delete o;
        display_report_output(impl); // fall back to another output
        break;
    }
}
static const struct wl_registry_listener registry_listener = {
    .global        = registry_global,
    .global_remove = registry_global_remove,
};

// ---------------------------------------------------------------------------
// Decorations (xdg-decoration): the real compositor draws a window's title
// bar when its app was told server_side
// ---------------------------------------------------------------------------
// Tell the server what the real compositor can do (protocol 22), if it
// changed.
void display_report_features(ViewerDisplayImpl *impl)
{
    if (!impl->conn || impl->protocol_version < 22) return;
    xwm_viewer_features f{};
    if (impl->decoration_mgr && !impl->ssd_refused) f.flags |= XWM_VIEWER_FEATURE_SSD;
    if (f.flags == impl->features_sent) return;
    impl->features_sent = f.flags;
    impl->conn->enqueue(XWM_MSG_VIEWER_FEATURES, &f, sizeof(f));
}

static void decoration_configure(void *data, struct zxdg_toplevel_decoration_v1 *, uint32_t mode)
{
    auto *vs = (ViewerSurface *)data;
    // Server side asked for and refused: tell the server, so apps draw
    // their own; granted (again): it can have them.
    if (vs->decoration_mode == XWM_DECORATION_SERVER_SIDE)
        vs->impl->ssd_refused = mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    else if (mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE)
        vs->impl->ssd_refused = false;
    display_report_features(vs->impl);
}
static const struct zxdg_toplevel_decoration_v1_listener decoration_listener = {
    .configure = decoration_configure,
};

// Ask the real compositor for the window's mode (before the toplevel's
// first commit, or with its next one).
void vs_apply_decoration(ViewerDisplayImpl *impl, ViewerSurface *vs)
{
    if (!impl->decoration_mgr || !vs->toplevel || !vs->decoration_mode) return;
    if (!vs->decoration) {
        vs->decoration =
            zxdg_decoration_manager_v1_get_toplevel_decoration(impl->decoration_mgr, vs->toplevel);
        zxdg_toplevel_decoration_v1_add_listener(vs->decoration, &decoration_listener, vs);
    }
    zxdg_toplevel_decoration_v1_set_mode(vs->decoration,
                                         vs->decoration_mode == XWM_DECORATION_SERVER_SIDE
                                             ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
                                             : ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

// SURFACE_PARENT: set vs's real parent, and its children's (vs's real
// toplevel was just made).  A parent not shown (hidden, or not here yet) is
// none, until it is.
void vs_apply_parents(ViewerDisplayImpl *impl, ViewerSurface *vs)
{
    if (!vs->toplevel) return;
    auto shown = [&](uint32_t id) -> xdg_toplevel * {
        auto it = impl->surfaces.find(id);
        return it != impl->surfaces.end() && !it->second->hidden ? it->second->toplevel : nullptr;
    };
    if (vs->parent_id) xdg_toplevel_set_parent(vs->toplevel, shown(vs->parent_id));
    for (auto &[id, child] : impl->surfaces)
        if (child != vs && child->parent_id == vs->id && child->toplevel && !child->hidden)
            xdg_toplevel_set_parent(child->toplevel, vs->toplevel);
}

static void vs_destroy_decoration(ViewerSurface *vs)
{
    if (vs->decoration) zxdg_toplevel_decoration_v1_destroy(vs->decoration);
    vs->decoration = nullptr;
}

void vs_apply_geometry(ViewerDisplayImpl *impl, ViewerSurface *vs)
{
    auto it = impl->window_geometries.find(vs->id);
    if (it != impl->window_geometries.end() && vs->xdg_surf) {
        const auto &g = it->second;
        xdg_surface_set_window_geometry(vs->xdg_surf, g.x, g.y, g.width, g.height);
    }
    // Its size limits too (double-buffered the same way)
    auto lim = impl->size_limits.find(vs->id);
    if (lim != impl->size_limits.end() && vs->toplevel) {
        const auto &l = lim->second;
        xdg_toplevel_set_min_size(vs->toplevel, l.min_width, l.min_height);
        xdg_toplevel_set_max_size(vs->toplevel, l.max_width, l.max_height);
    }
}

ViewerSurface *vs_create(ViewerDisplayImpl *impl, const xwm_surface_new &sn)
{
    if (sn.width > MAX_SURFACE_DIMENSION || sn.height > MAX_SURFACE_DIMENSION) {
        fprintf(stderr, "xw-view: surface %ux%u exceeds dimension limit\n", sn.width, sn.height);
        return nullptr;
    }
    auto *vs      = new ViewerSurface{};
    vs->id        = sn.surface_id;
    vs->format    = sn.format;
    vs->bufs.impl = impl;
    vs->bufs.id   = sn.surface_id;
    vs->width     = sn.width;
    vs->height    = sn.height;
    vs->impl      = impl;

    vs->wl_surf = wl_compositor_create_surface(impl->compositor);
    wl_surface_add_listener(vs->wl_surf, &vs_surface_listener, vs);
    if (impl->fractional_mgr) {
        vs->fractional_scale =
            wp_fractional_scale_manager_v1_get_fractional_scale(impl->fractional_mgr, vs->wl_surf);
        wp_fractional_scale_v1_add_listener(vs->fractional_scale, &vs_fractional_listener, vs);
    }
    apply_input_region(impl, vs->id, vs->wl_surf, false);
    vs_show(impl, vs);
    return vs;
}

void vs_destroy(ViewerSurface *vs)
{
    vs->on_outputs.clear();
    if (vs->impl) reselect_output(vs->impl);
    shm_clear(vs->bufs);
    if (vs->viewport) wp_viewport_destroy(vs->viewport);
    if (vs->fractional_scale) wp_fractional_scale_v1_destroy(vs->fractional_scale);
    vs_destroy_decoration(vs);
    if (vs->toplevel) xdg_toplevel_destroy(vs->toplevel);
    if (vs->xdg_surf) xdg_surface_destroy(vs->xdg_surf);
    if (vs->wl_surf) wl_surface_destroy(vs->wl_surf);
    delete vs;
}

// ---------------------------------------------------------------------------
// Render a received frame into the viewer window
// ---------------------------------------------------------------------------
bool apply_surface_scale(ViewerDisplayImpl *impl, uint32_t id, wl_surface *surf, wp_viewport *&vp,
                         uint32_t &buffer_scale, uint32_t w, uint32_t h, uint32_t scale)
{
    auto                        it = impl->viewports.find(id);
    const xwm_surface_viewport *v =
        impl->viewporter && it != impl->viewports.end() ? &it->second : nullptr;
    // A buffer that isn't a multiple of the scale would be a protocol error
    if (v || scale < 1 || w % scale || h % scale) scale = 1;
    const bool changed = scale != buffer_scale;
    if (changed) {
        wl_surface_set_buffer_scale(surf, (int32_t)scale);
        buffer_scale = scale;
    }
    if (v) {
        if (!vp) vp = wp_viewporter_get_viewport(impl->viewporter, surf);
        // A source outside this frame is meant for a frame still to come
        // (it would be a protocol error): the whole frame meanwhile.
        const bool fits = (int64_t)v->src_x + v->src_w <= (int64_t)w * 256 &&
                          (int64_t)v->src_y + v->src_h <= (int64_t)h * 256;
        if (fits)
            wp_viewport_set_source(vp, v->src_x, v->src_y, v->src_w, v->src_h);
        else
            wp_viewport_set_source(vp, wl_fixed_from_int(-1), wl_fixed_from_int(-1),
                                   wl_fixed_from_int(-1), wl_fixed_from_int(-1));
        wp_viewport_set_destination(vp, v->dst_w, v->dst_h);
    } else if (vp) {
        wp_viewport_destroy(vp);
        vp = nullptr;
    }
    return changed;
}

// Empty rects mean the whole image changed, including the first draw.
void vs_render_frame(ViewerDisplayImpl *impl, ViewerSurface *vs, const xwm_framebuffer &fb,
                     const std::vector<xwm_rect> &rects)
{
    // xwm_apply_frame keeps accumulating damage even without a mapped window.
    if (!vs->configured) return;
    vs->width    = fb.width;
    vs->height   = fb.height;
    bool changed = apply_surface_scale(impl, vs->id, vs->wl_surf, vs->viewport, vs->buffer_scale,
                                       fb.width, fb.height, fb.scale);
    if (changed)
        shm_note_damage(vs->bufs, fb.width, fb.height, {});
    else
        shm_note_damage(vs->bufs, fb.width, fb.height, rects);
    // No free buffer: drawn from the framebuffer when one is released.
    if (shm_draw(vs->bufs, vs->wl_surf, fb.pixels.data())) wl_surface_commit(vs->wl_surf);
    wl_display_flush(impl->display);
}

void display_redraw_surface(ViewerDisplayImpl *impl, uint32_t id)
{
    auto fb = impl->framebuffers.find(id);
    if (fb == impl->framebuffers.end() || fb->second.pixels.empty()) return;
    const xwm_framebuffer &f = fb->second;
    if (auto it = impl->surfaces.find(id); it != impl->surfaces.end()) {
        ViewerSurface *vs = it->second;
        if (!vs->configured) return;
        if (vs->bufs.width != f.width || vs->bufs.height != f.height) return;
        if (shm_draw(vs->bufs, vs->wl_surf, f.pixels.data())) wl_surface_commit(vs->wl_surf);
    } else if (auto pit = impl->popups.find(id); pit != impl->popups.end()) {
        ViewerPopup &pop = pit->second;
        if (!pop.wl_surf || (pop.real && !pop.configured)) return;
        if (pop.bufs.width != f.width || pop.bufs.height != f.height) return;
        if (shm_draw(pop.bufs, pop.wl_surf, f.pixels.data())) wl_surface_commit(pop.wl_surf);
    }
    wl_display_flush(impl->display);
}

void vs_apply_title(ViewerDisplayImpl *impl, ViewerSurface *vs)
{
    if (!vs->toplevel) return;
    const bool  stuck = impl->unresponsive.count(vs->id) != 0;
    std::string title = vs->title;
    if (title.empty() && !stuck) title = "xw-view";
    if (stuck) title += title.empty() ? "(not responding)" : " (not responding)";
    xdg_toplevel_set_title(vs->toplevel, title.c_str());
}

void vs_promote_pending(ViewerDisplayImpl *impl, PendingSurface &ps)
{
    auto *vs = vs_create(impl, ps.info);
    if (!vs) return;
    vs->title                          = ps.title;
    vs->app_id                         = ps.app_id;
    impl->surfaces[ps.info.surface_id] = vs;
    popup_show_children(impl, ps.info.surface_id);

    vs_apply_title(impl, vs);
    if (!ps.app_id.empty()) xdg_toplevel_set_app_id(vs->toplevel, ps.app_id.c_str());

    wl_display_flush(impl->display);
}

// ---------------------------------------------------------------------------
// Surface visibility toggle
// ---------------------------------------------------------------------------
void vs_hide(ViewerDisplayImpl *impl, ViewerSurface *vs)
{
    if (vs->hidden) return;
    vs->hidden             = true;
    vs->configured         = false;
    vs->configure_serial   = 0;
    vs->has_pending_config = false;
    vs->on_outputs.clear();
    reselect_output(impl);
    impl->wl_to_xwm_id.erase(vs->wl_surf);
    vs_destroy_decoration(vs);
    if (vs->toplevel) {
        xdg_toplevel_destroy(vs->toplevel);
        vs->toplevel = nullptr;
    }
    if (vs->xdg_surf) {
        xdg_surface_destroy(vs->xdg_surf);
        vs->xdg_surf = nullptr;
    }
    // Unmap the wl_surface by committing without a role
    if (vs->wl_surf) {
        wl_surface_attach(vs->wl_surf, nullptr, 0, 0);
        wl_surface_commit(vs->wl_surf);
    }
    wl_display_flush(impl->display);
}

void vs_show(ViewerDisplayImpl *impl, ViewerSurface *vs)
{
    if (!vs->hidden) return;
    vs->hidden = false;

    // Both initial creation and re-show start with an empty commit. A
    // display round trip need not deliver the new role's first configure.
    vs->xdg_surf = xdg_wm_base_get_xdg_surface(impl->wm_base, vs->wl_surf);
    xdg_surface_add_listener(vs->xdg_surf, &xdg_surf_listener, vs);
    vs->toplevel = xdg_surface_get_toplevel(vs->xdg_surf);
    xdg_toplevel_add_listener(vs->toplevel, &toplevel_listener, vs);
    vs_apply_title(impl, vs);
    if (!vs->app_id.empty()) xdg_toplevel_set_app_id(vs->toplevel, vs->app_id.c_str());
    vs_apply_geometry(impl, vs);
    vs_apply_decoration(impl, vs);
    vs_apply_parents(impl, vs);

    wl_surface_commit(vs->wl_surf);
    impl->wl_to_xwm_id[vs->wl_surf] = vs->id;
    wl_display_flush(impl->display);
}

// ---------------------------------------------------------------------------
// Cursor management
// ---------------------------------------------------------------------------
void vs_update_cursor(ViewerDisplayImpl *impl, const xwm_cursor &hdr, const uint8_t *pixels)
{
    if (!impl->pointer) return;

    if (hdr.width == 0 || hdr.height == 0) {
        wl_pointer_set_cursor(impl->pointer, impl->pointer_serial, nullptr, 0, 0);
        return;
    }

    if (!impl->cursor_surf) impl->cursor_surf = wl_compositor_create_surface(impl->compositor);

    if (hdr.width > MAX_SURFACE_DIMENSION || hdr.height > MAX_SURFACE_DIMENSION) {
        fprintf(stderr, "xw-view: cursor %ux%u exceeds dimension limit\n", hdr.width, hdr.height);
        return;
    }
    size_t size         = (size_t)hdr.width * hdr.height * 4;
    bool   dims_changed = (hdr.width != impl->cursor_width || hdr.height != impl->cursor_height);
    if (size > impl->cursor_size || dims_changed) {
        if (impl->cursor_buf) wl_buffer_destroy(impl->cursor_buf);
        if (size > impl->cursor_size) {
            if (impl->cursor_shm) munmap(impl->cursor_shm, impl->cursor_size);
            if (impl->cursor_fd >= 0) close(impl->cursor_fd);

            impl->cursor_fd = memfd_create("xwm-cursor", MFD_CLOEXEC);
            if (impl->cursor_fd < 0 || ftruncate(impl->cursor_fd, (off_t)size) < 0) {
                fprintf(stderr, "xw-view: cursor shm alloc failed\n");
                if (impl->cursor_fd >= 0) {
                    close(impl->cursor_fd);
                    impl->cursor_fd = -1;
                }
                impl->cursor_size = 0;
                return;
            }
            impl->cursor_shm =
                mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, impl->cursor_fd, 0);
            if (impl->cursor_shm == MAP_FAILED) {
                fprintf(stderr, "xw-view: cursor mmap failed\n");
                close(impl->cursor_fd);
                impl->cursor_fd   = -1;
                impl->cursor_shm  = nullptr;
                impl->cursor_size = 0;
                return;
            }
            impl->cursor_size = size;
        }

        impl->cursor_width  = hdr.width;
        impl->cursor_height = hdr.height;

        struct wl_shm_pool *pool = wl_shm_create_pool(impl->shm, impl->cursor_fd, (int32_t)size);
        impl->cursor_buf =
            wl_shm_pool_create_buffer(pool, 0, (int32_t)hdr.width, (int32_t)hdr.height,
                                      (int32_t)hdr.width * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
    }

    memcpy(impl->cursor_shm, pixels, size);
    // A scale-N cursor shows at its logical size; the hotspot is logical.
    uint32_t scale = hdr.scale;
    if (scale < 1 || scale > XWM_MAX_BUFFER_SCALE || hdr.width % scale || hdr.height % scale)
        scale = 1;
    if (scale != impl->cursor_scale) {
        wl_surface_set_buffer_scale(impl->cursor_surf, (int32_t)scale);
        impl->cursor_scale = scale;
    }
    wl_surface_attach(impl->cursor_surf, impl->cursor_buf, 0, 0);
    wl_surface_damage_buffer(impl->cursor_surf, 0, 0, (int32_t)hdr.width, (int32_t)hdr.height);
    wl_surface_commit(impl->cursor_surf);

    wl_pointer_set_cursor(impl->pointer, impl->pointer_serial, impl->cursor_surf, hdr.hotspot_x,
                          hdr.hotspot_y);
}

// Cursor names (CSS / freedesktop cursor spec) of the wp_cursor_shape_v1
// shapes, and the X11 names older themes use instead.
static const char *const shape_names[][2] = {
    {nullptr, nullptr},
    {"default", "left_ptr"},
    {"context-menu", "left_ptr"},
    {"help", "question_arrow"},
    {"pointer", "hand2"},
    {"progress", "left_ptr_watch"},
    {"wait", "watch"},
    {"cell", "plus"},
    {"crosshair", "cross"},
    {"text", "xterm"},
    {"vertical-text", "xterm"},
    {"alias", "dnd-link"},
    {"copy", "dnd-copy"},
    {"move", "dnd-move"},
    {"no-drop", "dnd-none"},
    {"not-allowed", "crossed_circle"},
    {"grab", "hand1"},
    {"grabbing", "hand1"},
    {"e-resize", "right_side"},
    {"n-resize", "top_side"},
    {"ne-resize", "top_right_corner"},
    {"nw-resize", "top_left_corner"},
    {"s-resize", "bottom_side"},
    {"se-resize", "bottom_right_corner"},
    {"sw-resize", "bottom_left_corner"},
    {"w-resize", "left_side"},
    {"ew-resize", "sb_h_double_arrow"},
    {"ns-resize", "sb_v_double_arrow"},
    {"nesw-resize", "fd_double_arrow"},
    {"nwse-resize", "bd_double_arrow"},
    {"col-resize", "sb_h_double_arrow"},
    {"row-resize", "sb_v_double_arrow"},
    {"all-scroll", "fleur"},
    {"zoom-in", "left_ptr"},
    {"zoom-out", "left_ptr"},
};
static_assert(sizeof(shape_names) / sizeof(shape_names[0]) == XWM_CURSOR_SHAPE_MAX + 1,
              "a name for every shape");

void vs_set_cursor_shape(ViewerDisplayImpl *impl, uint32_t shape)
{
    if (!impl->pointer || shape < 1 || shape > XWM_CURSOR_SHAPE_MAX) return;
    if (impl->cursor_shape_mgr) {
        if (!impl->cursor_shape_dev)
            impl->cursor_shape_dev =
                wp_cursor_shape_manager_v1_get_pointer(impl->cursor_shape_mgr, impl->pointer);
        wp_cursor_shape_device_v1_set_shape(impl->cursor_shape_dev, impl->pointer_serial, shape);
        return;
    }

    // No cursor-shape support: draw the theme's cursor at the output scale.
    int scale = 1;
    for (auto *o : impl->outputs) scale = std::max(scale, o->scale);
    scale = std::min(scale, 8);
    if (!impl->cursor_theme || impl->cursor_theme_scale != scale) {
        if (impl->cursor_theme) wl_cursor_theme_destroy(impl->cursor_theme);
        const char *size_env = getenv("XCURSOR_SIZE");
        long        size     = size_env ? strtol(size_env, nullptr, 10) : 0;
        if (size <= 0 || size > 256) size = 24;
        impl->cursor_theme =
            wl_cursor_theme_load(getenv("XCURSOR_THEME"), (int)size * scale, impl->shm);
        impl->cursor_theme_scale = scale;
    }
    if (!impl->cursor_theme) return;
    wl_cursor *c = wl_cursor_theme_get_cursor(impl->cursor_theme, shape_names[shape][0]);
    if (!c) c = wl_cursor_theme_get_cursor(impl->cursor_theme, shape_names[shape][1]);
    if (!c) c = wl_cursor_theme_get_cursor(impl->cursor_theme, "left_ptr");
    if (!c || c->image_count == 0) return;
    wl_cursor_image *img = c->images[0];
    wl_buffer       *buf = wl_cursor_image_get_buffer(img); // owned by the theme
    if (!buf) return;
    if (!impl->cursor_surf) impl->cursor_surf = wl_compositor_create_surface(impl->compositor);
    if ((uint32_t)scale != impl->cursor_scale) {
        wl_surface_set_buffer_scale(impl->cursor_surf, scale);
        impl->cursor_scale = (uint32_t)scale;
    }
    wl_surface_attach(impl->cursor_surf, buf, 0, 0);
    wl_surface_damage_buffer(impl->cursor_surf, 0, 0, (int32_t)img->width, (int32_t)img->height);
    wl_surface_commit(impl->cursor_surf);
    wl_pointer_set_cursor(impl->pointer, impl->pointer_serial, impl->cursor_surf,
                          (int32_t)img->hotspot_x / scale, (int32_t)img->hotspot_y / scale);
}

// ---------------------------------------------------------------------------
// ViewerDisplay public API
// ---------------------------------------------------------------------------
ViewerDisplay::ViewerDisplay() : impl_(new ViewerDisplayImpl{}) {}

ViewerDisplay::~ViewerDisplay()
{
    input_cleanup(impl_);

    picker_destroy(impl_->picker);
    impl_->picker = nullptr;

    for (auto &[id, vs] : impl_->surfaces) vs_destroy(vs);

    if (impl_->cursor_buf) wl_buffer_destroy(impl_->cursor_buf);
    if (impl_->cursor_theme) wl_cursor_theme_destroy(impl_->cursor_theme);
    if (impl_->cursor_shape_mgr) wp_cursor_shape_manager_v1_destroy(impl_->cursor_shape_mgr);
    if (impl_->viewporter) wp_viewporter_destroy(impl_->viewporter);
    if (impl_->fractional_mgr) wp_fractional_scale_manager_v1_destroy(impl_->fractional_mgr);
    if (impl_->decoration_mgr) zxdg_decoration_manager_v1_destroy(impl_->decoration_mgr);
    if (impl_->cursor_shm) munmap(impl_->cursor_shm, impl_->cursor_size);
    if (impl_->cursor_fd >= 0) close(impl_->cursor_fd);
    if (impl_->cursor_surf) wl_surface_destroy(impl_->cursor_surf);

    // The server connection is going away. Drop GLib watches without sending.
    impl_->conn = nullptr;
    cancel_fetches(impl_, XWM_MSG_SEL_FETCHED);
    cancel_fetches(impl_, XWM_MSG_PSEL_FETCHED);
    primary_selection_cleanup(impl_);
    if (impl_->sel_source) wl_data_source_destroy(impl_->sel_source);
    if (impl_->dnd_source) wl_data_source_destroy(impl_->dnd_source);
    if (impl_->incoming_offer) wl_data_offer_destroy(impl_->incoming_offer);
    if (impl_->data_device) wl_data_device_release(impl_->data_device);
    if (impl_->data_device_manager) wl_data_device_manager_destroy(impl_->data_device_manager);

    for (auto *o : impl_->outputs) {
        if (wl_output_get_version(o->output) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
            wl_output_release(o->output);
        else
            wl_output_destroy(o->output);
        delete o;
    }
    impl_->outputs.clear();

    if (impl_->wm_base) xdg_wm_base_destroy(impl_->wm_base);
    if (impl_->shm) wl_shm_destroy(impl_->shm);
    if (impl_->subcompositor) wl_subcompositor_destroy(impl_->subcompositor);
    if (impl_->compositor) wl_compositor_destroy(impl_->compositor);
    if (impl_->registry) wl_registry_destroy(impl_->registry);
    if (impl_->display) wl_display_disconnect(impl_->display);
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
    impl_->picker  = picker_create(impl_);
    return true;
}

void ViewerDisplay::run(ViewerConnection &conn) { picker_run(impl_->picker, &conn); }
