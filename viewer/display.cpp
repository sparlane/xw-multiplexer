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
#include <cctype>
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
    auto *vs       = (ViewerSurface *)data;
    vs->configured = true;
    if (vs->has_pending_config && vs->impl && vs->impl->conn && !vs->hidden) {
        xwm_surface_configure cfg{};
        cfg.surface_id = vs->id;
        cfg.width      = vs->pending_config_width;
        cfg.height     = vs->pending_config_height;
        cfg.state      = configure_state_for(vs->impl, vs->pending_config_state);
        xwm_send(vs->impl->conn->fd(), XWM_MSG_SURFACE_CONFIGURE, &cfg, sizeof(cfg));
        vs->has_pending_config = false;
    }
    vs->configure_serial = serial;
    xdg_surface_ack_configure(surf, serial);

    // After vs_show() re-creates the xdg_toplevel, reattach the last frame
    if (vs->needs_reattach) {
        vs->needs_reattach = false;
        if (vs->impl) display_redraw_surface(vs->impl, vs->id);
    }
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
    xwm_send(impl->conn->fd(), XWM_MSG_VIEWER_OUTPUT, buf, sizeof(buf));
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
// Window filtering helpers
// ---------------------------------------------------------------------------
static bool filter_pattern_matches(const std::string &pattern, const std::string &title,
                                   const std::string &app_id)
{
    auto ci_contains = [](const std::string &haystack, const std::string &needle) {
        return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                           [](unsigned char a, unsigned char b) {
                               return std::tolower(a) == std::tolower(b);
                           }) != haystack.end();
    };
    return ci_contains(title, pattern) || ci_contains(app_id, pattern);
}

// Returns true if, given the current filter config, this pending surface
// should be promoted to a visible window.
static bool pending_should_show(ViewerDisplayImpl *impl, const PendingSurface &ps)
{
    if (!impl->filter_pattern.empty())
        return filter_pattern_matches(impl->filter_pattern, ps.title, ps.app_id);
    // filter_ids case: never put in pending, handled at SURFACE_NEW time
    return true;
}

// ---------------------------------------------------------------------------
// Create a viewer window for a new surface
// ---------------------------------------------------------------------------
static void vs_destroy(ViewerSurface *vs);

// The app's window geometry and size limits on our real window, if it set
// any (applied by the next commit).
// ---------------------------------------------------------------------------
// Decorations (xdg-decoration): the real compositor draws a window's title
// bar when its app was told server_side
// ---------------------------------------------------------------------------
// Tell the server what the real compositor can do (protocol 22), if it
// changed.
static void display_report_features(ViewerDisplayImpl *impl)
{
    if (!impl->conn || impl->protocol_version < 22) return;
    xwm_viewer_features f{};
    if (impl->decoration_mgr && !impl->ssd_refused) f.flags |= XWM_VIEWER_FEATURE_SSD;
    if (f.flags == impl->features_sent) return;
    impl->features_sent = f.flags;
    xwm_send(impl->conn->fd(), XWM_MSG_VIEWER_FEATURES, &f, sizeof(f));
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
static void vs_apply_decoration(ViewerDisplayImpl *impl, ViewerSurface *vs)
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
static void vs_apply_parents(ViewerDisplayImpl *impl, ViewerSurface *vs)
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

static void vs_apply_geometry(ViewerDisplayImpl *impl, ViewerSurface *vs)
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

static ViewerSurface *vs_create(ViewerDisplayImpl *impl, const xwm_surface_new &sn)
{
    auto *vs               = new ViewerSurface{};
    vs->id                 = sn.surface_id;
    vs->format             = sn.format;
    vs->bufs.impl          = impl;
    vs->bufs.id            = sn.surface_id;
    vs->width              = sn.width;
    vs->height             = sn.height;
    vs->configured         = false;
    vs->impl               = impl;
    vs->has_pending_config = false;

    vs->wl_surf = wl_compositor_create_surface(impl->compositor);
    wl_surface_add_listener(vs->wl_surf, &vs_surface_listener, vs);
    if (impl->fractional_mgr) {
        vs->fractional_scale =
            wp_fractional_scale_manager_v1_get_fractional_scale(impl->fractional_mgr, vs->wl_surf);
        wp_fractional_scale_v1_add_listener(vs->fractional_scale, &vs_fractional_listener, vs);
    }
    apply_input_region(impl, vs->id, vs->wl_surf, false);
    vs->xdg_surf = xdg_wm_base_get_xdg_surface(impl->wm_base, vs->wl_surf);
    xdg_surface_add_listener(vs->xdg_surf, &xdg_surf_listener, vs);

    vs->toplevel = xdg_surface_get_toplevel(vs->xdg_surf);
    xdg_toplevel_add_listener(vs->toplevel, &toplevel_listener, vs);
    xdg_toplevel_set_title(vs->toplevel, "xw-view");
    vs_apply_geometry(impl, vs);
    vs_apply_parents(impl, vs); // (its own parent once SURFACE_PARENT comes)

    wl_surface_commit(vs->wl_surf);
    wl_display_roundtrip(impl->display); // wait for configure

    if (sn.width > MAX_SURFACE_DIMENSION || sn.height > MAX_SURFACE_DIMENSION) {
        fprintf(stderr, "xw-view: surface %ux%u exceeds dimension limit\n", sn.width, sn.height);
        vs_destroy(vs);
        return nullptr;
    }

    impl->wl_to_xwm_id[vs->wl_surf] = vs->id;
    return vs;
}

static void vs_destroy(ViewerSurface *vs)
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

static void vs_start_move(ViewerDisplayImpl *impl, uint32_t surface_id)
{
    auto it = impl->surfaces.find(surface_id);
    if (it == impl->surfaces.end()) return;
    if (it->second->hidden || !it->second->toplevel) return;
    if (!impl->seat || impl->last_button_serial == 0) return;
    XWM_LOG_DEBUG << "xw-view: starting move for surface " << surface_id << std::endl;
    xdg_toplevel_move(it->second->toplevel, impl->seat, impl->last_button_serial);
}

static void vs_start_resize(ViewerDisplayImpl *impl, uint32_t surface_id, uint32_t edges)
{
    auto it = impl->surfaces.find(surface_id);
    if (it == impl->surfaces.end()) return;
    if (it->second->hidden || !it->second->toplevel) return;
    if (!impl->seat || impl->last_button_serial == 0) return;
    XWM_LOG_DEBUG << "xw-view: starting resize for surface " << surface_id << " edges=" << edges
                  << std::endl;
    xdg_toplevel_resize(it->second->toplevel, impl->seat, impl->last_button_serial, edges);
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

// pixels: the whole surface.  rects: the parts that changed (nullptr or
// empty = everything); only those are copied and damaged when possible.
static void vs_render_frame(ViewerDisplayImpl *impl, ViewerSurface *vs, const xwm_frame &fr,
                            const uint8_t *pixels, const std::vector<xwm_rect> *rects = nullptr)
{
    if (fr.width > MAX_SURFACE_DIMENSION || fr.height > MAX_SURFACE_DIMENSION) {
        fprintf(stderr, "xw-view: frame %ux%u exceeds dimension limit\n", fr.width, fr.height);
        return;
    }
    static const std::vector<xwm_rect> everything;
    vs->width  = fr.width;
    vs->height = fr.height;
    shm_note_damage(vs->bufs, fr.width, fr.height, rects ? *rects : everything);
    if (vs->hidden) return; // vs_show draws it from the framebuffer

    // Show scale-N content at its logical size (or its viewport)
    if (apply_surface_scale(impl, vs->id, vs->wl_surf, vs->viewport, vs->buffer_scale, fr.width,
                            fr.height, fr.buffer_scale))
        shm_note_damage(vs->bufs, fr.width, fr.height, everything); // logical size changed
    if (vs->needs_reattach) return; // waiting for the configure after vs_show
    // No free buffer: drawn from the framebuffer when one is released.
    if (shm_draw(vs->bufs, vs->wl_surf, pixels)) wl_surface_commit(vs->wl_surf);
    wl_display_flush(impl->display);
}

void display_redraw_surface(ViewerDisplayImpl *impl, uint32_t id)
{
    auto fb = impl->framebuffers.find(id);
    if (fb == impl->framebuffers.end() || fb->second.pixels.empty()) return;
    const xwm_framebuffer &f = fb->second;
    if (auto it = impl->surfaces.find(id); it != impl->surfaces.end()) {
        ViewerSurface *vs = it->second;
        if (vs->hidden || vs->needs_reattach) return;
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
    if (title.empty() && !stuck) return;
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

    auto fb_it = impl->framebuffers.find(ps.info.surface_id);
    if (fb_it != impl->framebuffers.end() && !fb_it->second.pixels.empty()) {
        const xwm_framebuffer &fb = fb_it->second;
        xwm_frame              fr{};
        fr.surface_id       = ps.info.surface_id;
        fr.width            = fb.width;
        fr.height           = fb.height;
        fr.format           = fb.format;
        fr.buffer_scale     = fb.scale;
        fr.pixel_data_bytes = (uint32_t)fb.pixels.size();
        vs_render_frame(impl, vs, fr, fb.pixels.data());
    }

    wl_display_flush(impl->display);
}

// ---------------------------------------------------------------------------
// Surface visibility toggle
// ---------------------------------------------------------------------------
void vs_hide(ViewerDisplayImpl *impl, ViewerSurface *vs)
{
    if (vs->hidden) return;
    vs->hidden = true;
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

    // The configure after the new role draws the surface's current pixels
    // (display_redraw_surface), with their buffer scale, which may have
    // changed while hidden.
    auto fb_it = impl->framebuffers.find(vs->id);
    if (fb_it != impl->framebuffers.end()) {
        const auto &fb = fb_it->second;
        shm_note_damage(vs->bufs, fb.width, fb.height, {});
        apply_surface_scale(impl, vs->id, vs->wl_surf, vs->viewport, vs->buffer_scale, fb.width,
                            fb.height, fb.scale);
    }

    // Recreate the xdg role on the existing wl_surface
    vs->xdg_surf = xdg_wm_base_get_xdg_surface(impl->wm_base, vs->wl_surf);
    xdg_surface_add_listener(vs->xdg_surf, &xdg_surf_listener, vs);
    vs->toplevel = xdg_surface_get_toplevel(vs->xdg_surf);
    xdg_toplevel_add_listener(vs->toplevel, &toplevel_listener, vs);
    vs_apply_title(impl, vs);
    if (!vs->app_id.empty()) xdg_toplevel_set_app_id(vs->toplevel, vs->app_id.c_str());
    vs_apply_geometry(impl, vs);
    vs_apply_decoration(impl, vs);
    vs_apply_parents(impl, vs);

    vs->configured     = false;
    vs->needs_reattach = true; // configure callback will reattach the buffer
    wl_surface_commit(vs->wl_surf);
    impl->wl_to_xwm_id[vs->wl_surf] = vs->id;
    wl_display_flush(impl->display);
}

// ---------------------------------------------------------------------------
// Cursor management
// ---------------------------------------------------------------------------
static void vs_update_cursor(ViewerDisplayImpl *impl, const xwm_cursor &hdr, const uint8_t *pixels)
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

static void vs_set_cursor_shape(ViewerDisplayImpl *impl, uint32_t shape)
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

    // Clipboard cleanup
    primary_selection_cleanup(impl_);
    for (auto &[mime, fd] : impl_->sel_pending_sends) close(fd);
    for (auto &[mime, fd] : impl_->dnd_pending_sends) close(fd);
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

// ---------------------------------------------------------------------------
// XWM message dispatcher — called from picker.cpp's GLib fd source
// ---------------------------------------------------------------------------
void handle_xwm_message(ViewerDisplayImpl *impl, const xwm_msg_header &hdr,
                        std::vector<uint8_t> &payload)
{
    switch ((xwm_msg_type)hdr.msg_type) {
    case XWM_MSG_HELLO: {
        xwm_hello h{};
        memcpy(&h, payload.data(), std::min(payload.size(), sizeof(h)));
        uint32_t agreed = xwm_agree_version(XWM_PROTOCOL_MIN_VERSION, XWM_PROTOCOL_VERSION,
                                            h.min_version, h.version);
        if (payload.size() < sizeof(xwm_hello) || !agreed) {
            fprintf(stderr, "xw-view: the server speaks protocol %u..%u, we speak %u..%u\n",
                    h.min_version, h.version, XWM_PROTOCOL_MIN_VERSION, XWM_PROTOCOL_VERSION);
            if (impl->main_loop)
                g_main_loop_quit(impl->main_loop);
            else
                impl->running = false;
            break;
        }
        h.session_name[sizeof(h.session_name) - 1] = '\0';
        impl->protocol_version                     = agreed;
        XWM_LOG_INFO << "xw-view: connected to session '" << h.session_name << "' (protocol "
                     << agreed << ")\n";
        display_report_features(impl);
        break;
    }
    case XWM_MSG_SURFACE_NEW: {
        if (payload.size() < sizeof(xwm_surface_new)) break;
        auto *sn = (const xwm_surface_new *)payload.data();
        if (sn->role == XWM_SURFACE_ROLE_POPUP && impl->popups.count(sn->surface_id) &&
            impl->popups[sn->surface_id].real) {
            ViewerPopup &pop = impl->popups[sn->surface_id];
            pop.x            = sn->popup_x;
            pop.y            = sn->popup_y;
            pop.width        = sn->width;
            pop.height       = sn->height;
        } else if (sn->role == XWM_SURFACE_ROLE_POPUP) {
            ViewerPopup pop{};
            pop.id                       = sn->surface_id;
            pop.parent_id                = sn->parent_id;
            pop.x                        = sn->popup_x;
            pop.y                        = sn->popup_y;
            pop.width                    = sn->width;
            pop.height                   = sn->height;
            impl->popups[sn->surface_id] = std::move(pop);
            XWM_LOG_DEBUG << "xw-view: new popup id=" << sn->surface_id
                          << " parent=" << sn->parent_id << " at " << sn->popup_x << ","
                          << sn->popup_y << "\n";
        } else if (!impl->filter_ids.empty()) {
            if (impl->filter_ids.count(sn->surface_id)) {
                XWM_LOG_DEBUG << "xw-view: new surface id=" << sn->surface_id << " " << sn->width
                              << "x" << sn->height << "\n";
                auto *vs = vs_create(impl, *sn);
                if (vs) {
                    impl->surfaces[sn->surface_id] = vs;
                    popup_show_children(impl, sn->surface_id);
                    picker_refresh(impl->picker);
                }
            } else {
                XWM_LOG_DEBUG << "xw-view: ignoring surface id=" << sn->surface_id
                              << " (not in --surface filter)\n";
                impl->ignored_surfaces.insert(sn->surface_id);
            }
        } else if (!impl->filter_pattern.empty()) {
            XWM_LOG_DEBUG << "xw-view: pending surface id=" << sn->surface_id
                          << " (waiting for title match)\n";
            PendingSurface ps{};
            ps.info                                = *sn;
            impl->pending_surfaces[sn->surface_id] = std::move(ps);
            picker_refresh(impl->picker);
        } else {
            XWM_LOG_DEBUG << "xw-view: new surface id=" << sn->surface_id << " " << sn->width << "x"
                          << sn->height << "\n";
            auto *vs = vs_create(impl, *sn);
            if (vs) {
                impl->surfaces[sn->surface_id] = vs;
                popup_show_children(impl, sn->surface_id);
                picker_refresh(impl->picker);
            }
        }
        break;
    }
    case XWM_MSG_SURFACE_DEL: {
        if (payload.size() < sizeof(xwm_surface_del)) break;
        auto *sd = (const xwm_surface_del *)payload.data();
        XWM_LOG_DEBUG << "xw-view: surface " << sd->surface_id << " gone\n";
        impl->framebuffers.erase(sd->surface_id);
        impl->ignored_surfaces.erase(sd->surface_id);
        impl->input_regions.erase(sd->surface_id);
        impl->stack_orders.erase(sd->surface_id);
        impl->viewports.erase(sd->surface_id);
        impl->window_geometries.erase(sd->surface_id);
        impl->size_limits.erase(sd->surface_id);
        impl->unresponsive.erase(sd->surface_id);
        popup_destroy_children(impl, sd->surface_id);
        auto pop_it = impl->popups.find(sd->surface_id);
        if (pop_it != impl->popups.end()) {
            popup_destroy_wayland(impl, pop_it->second);
            impl->popups.erase(pop_it);
            wl_display_flush(impl->display);
            break;
        }
        auto pend_it = impl->pending_surfaces.find(sd->surface_id);
        if (pend_it != impl->pending_surfaces.end()) {
            impl->pending_surfaces.erase(pend_it);
            picker_refresh(impl->picker);
            break;
        }
        auto it = impl->surfaces.find(sd->surface_id);
        if (it != impl->surfaces.end()) {
            impl->wl_to_xwm_id.erase(it->second->wl_surf);
            vs_destroy(it->second);
            impl->surfaces.erase(it);
            wl_display_flush(impl->display); // else the window stays until the next flush
            picker_refresh(impl->picker);
        }
        break;
    }
    case XWM_MSG_SURFACE_INPUT_REGION: {
        if (payload.size() < sizeof(xwm_surface_input_region)) break;
        xwm_surface_input_region irh;
        memcpy(&irh, payload.data(), sizeof(irh));
        const bool all = irh.flags & XWM_INPUT_REGION_ALL;
        if ((!all && irh.num_rects > XWM_MAX_INPUT_REGION_RECTS) ||
            payload.size() <
                sizeof(irh) + (size_t)(all ? 0 : irh.num_rects) * sizeof(xwm_region_rect)) {
            fprintf(stderr, "xw-view: bad SURFACE_INPUT_REGION, discarding\n");
            break;
        }
        auto &ir = impl->input_regions[irh.surface_id];
        ir.all   = all;
        ir.rects.resize(all ? 0 : irh.num_rects);
        if (!ir.rects.empty())
            memcpy(ir.rects.data(), payload.data() + sizeof(irh),
                   ir.rects.size() * sizeof(xwm_region_rect));
        // Apply to the surface if it's shown (a commit applies it; a toplevel
        // that isn't configured yet picks it up on its first commit).
        auto tl = impl->surfaces.find(irh.surface_id);
        if (tl != impl->surfaces.end())
            apply_input_region(impl, irh.surface_id, tl->second->wl_surf,
                               tl->second->configured && !tl->second->hidden);
        auto pp = impl->popups.find(irh.surface_id);
        if (pp != impl->popups.end() && pp->second.wl_surf)
            apply_input_region(impl, irh.surface_id, pp->second.wl_surf, true);
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_POPUP_ABANDON: {
        // The server places this popup now: replace a real popup with a
        // subsurface (its position follows as POPUP_POSITION).
        if (payload.size() < sizeof(xwm_popup_abandon)) break;
        xwm_popup_abandon m;
        memcpy(&m, payload.data(), sizeof(m));
        auto it = impl->popups.find(m.surface_id);
        if (it == impl->popups.end() || !it->second.real) break;
        popup_destroy_children(impl, m.surface_id); // shown again on the new parent surface
        popup_destroy_wayland(impl, it->second);
        auto fb = impl->framebuffers.find(m.surface_id);
        if (fb != impl->framebuffers.end() && !fb->second.pixels.empty())
            popup_render_frame(impl, it->second, fb->second.width, fb->second.height,
                               fb->second.scale, fb->second.pixels.data());
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_POPUP_PLACE: {
        if (payload.size() < sizeof(xwm_popup_place)) break;
        xwm_popup_place        m;
        xwm_popup_place_parent parent{};
        memcpy(&m, payload.data(), sizeof(m));
        if (payload.size() >= sizeof(m) + sizeof(parent))
            memcpy(&parent, payload.data() + sizeof(m), sizeof(parent));
        handle_popup_place(impl, m, parent);
        break;
    }
    case XWM_MSG_SURFACE_STACK:
        popup_set_stack(impl, payload);
        break;
    case XWM_MSG_SURFACE_GEOMETRY: {
        // Set now, applied by the commit of the FRAME that follows (or the
        // window's first commit).
        xwm_surface_geometry g;
        if (payload.size() < sizeof(g)) break;
        memcpy(&g, payload.data(), sizeof(g));
        if (g.width <= 0 || g.height <= 0) break;
        impl->window_geometries[g.surface_id] = g;
        auto tl                               = impl->surfaces.find(g.surface_id);
        if (tl != impl->surfaces.end() && !tl->second->hidden) vs_apply_geometry(impl, tl->second);
        auto pp = impl->popups.find(g.surface_id);
        if (pp != impl->popups.end()) popup_apply_geometry(impl, pp->second);
        break;
    }
    case XWM_MSG_SURFACE_SIZE_LIMITS: {
        // Like SURFACE_GEOMETRY: set now, applied by the next commit.
        xwm_surface_size_limits l;
        if (payload.size() < sizeof(l)) break;
        memcpy(&l, payload.data(), sizeof(l));
        // Nothing the real compositor would call a protocol error
        auto ok = [](int32_t v) { return v >= 0 && v <= (int32_t)MAX_SURFACE_DIMENSION; };
        if (!ok(l.min_width) || !ok(l.min_height) || !ok(l.max_width) || !ok(l.max_height) ||
            (l.max_width && l.min_width > l.max_width) ||
            (l.max_height && l.min_height > l.max_height))
            break;
        impl->size_limits[l.surface_id] = l;
        auto tl                         = impl->surfaces.find(l.surface_id);
        if (tl != impl->surfaces.end() && !tl->second->hidden) vs_apply_geometry(impl, tl->second);
        break;
    }
    case XWM_MSG_SURFACE_VIEWPORT: {
        xwm_surface_viewport v;
        if (payload.size() < sizeof(v)) break;
        memcpy(&v, payload.data(), sizeof(v));
        if (v.src_w <= 0 || v.src_h <= 0 || v.src_x < 0 || v.src_y < 0 || v.dst_w <= 0 ||
            v.dst_h <= 0 || v.dst_w > (int32_t)MAX_SURFACE_DIMENSION ||
            v.dst_h > (int32_t)MAX_SURFACE_DIMENSION)
            impl->viewports.erase(v.surface_id);
        else
            impl->viewports[v.surface_id] = v;
        // Show the frame we have with it (a commit applies it)
        auto fb = impl->framebuffers.find(v.surface_id);
        if (fb == impl->framebuffers.end() || fb->second.pixels.empty()) break;
        const auto &f = fb->second;
        if (auto tl = impl->surfaces.find(v.surface_id); tl != impl->surfaces.end()) {
            ViewerSurface *vs = tl->second;
            if (vs->hidden || vs->needs_reattach || !vs->configured) break;
            apply_surface_scale(impl, vs->id, vs->wl_surf, vs->viewport, vs->buffer_scale, f.width,
                                f.height, f.scale);
            wl_surface_commit(vs->wl_surf);
        } else if (auto pp = impl->popups.find(v.surface_id); pp != impl->popups.end()) {
            ViewerPopup &pop = pp->second;
            if (!pop.wl_surf || (pop.real && !pop.configured)) break;
            apply_surface_scale(impl, pop.id, pop.wl_surf, pop.viewport, pop.buffer_scale, f.width,
                                f.height, f.scale);
            wl_surface_commit(pop.wl_surf);
        }
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_POPUP_POSITION: {
        if (payload.size() < sizeof(xwm_popup_position)) break;
        xwm_popup_position pp;
        memcpy(&pp, payload.data(), sizeof(pp));
        popup_move(impl, pp.surface_id, pp.x, pp.y);
        break;
    }
    case XWM_MSG_SURFACE_MOVE: {
        if (payload.size() < sizeof(xwm_surface_move)) break;
        auto *sm = (const xwm_surface_move *)payload.data();
        vs_start_move(impl, sm->surface_id);
        break;
    }
    case XWM_MSG_SURFACE_RESIZE: {
        if (payload.size() < sizeof(xwm_surface_resize)) break;
        auto *sr = (const xwm_surface_resize *)payload.data();
        vs_start_resize(impl, sr->surface_id, sr->edges);
        break;
    }
    case XWM_MSG_SURFACE_MAXIMIZE: {
        if (payload.size() < sizeof(xwm_surface_maximize)) break;
        auto *sm = (const xwm_surface_maximize *)payload.data();
        auto  it = impl->surfaces.find(sm->surface_id);
        if (it != impl->surfaces.end() && !it->second->hidden && it->second->toplevel)
            xdg_toplevel_set_maximized(it->second->toplevel);
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_SURFACE_UNMAXIMIZE: {
        if (payload.size() < sizeof(xwm_surface_unmaximize)) break;
        auto *su = (const xwm_surface_unmaximize *)payload.data();
        auto  it = impl->surfaces.find(su->surface_id);
        if (it != impl->surfaces.end() && !it->second->hidden && it->second->toplevel)
            xdg_toplevel_unset_maximized(it->second->toplevel);
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_SURFACE_FULLSCREEN: {
        if (payload.size() < sizeof(xwm_surface_fullscreen)) break;
        xwm_surface_fullscreen sf;
        memcpy(&sf, payload.data(), sizeof(sf));
        auto it = impl->surfaces.find(sf.surface_id);
        if (it == impl->surfaces.end() || it->second->hidden || !it->second->toplevel) break;
        // On the output the real compositor picks (the one the window is on)
        if (sf.fullscreen)
            xdg_toplevel_set_fullscreen(it->second->toplevel, nullptr);
        else
            xdg_toplevel_unset_fullscreen(it->second->toplevel);
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_SURFACE_DECORATION: {
        if (payload.size() < sizeof(xwm_surface_decoration)) break;
        xwm_surface_decoration sd;
        memcpy(&sd, payload.data(), sizeof(sd));
        auto it = impl->surfaces.find(sd.surface_id);
        if (it == impl->surfaces.end()) break;
        it->second->decoration_mode = sd.mode;
        vs_apply_decoration(impl, it->second); // the real configure follows
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_SURFACE_PARENT: {
        if (payload.size() < sizeof(xwm_surface_parent)) break;
        xwm_surface_parent sp;
        memcpy(&sp, payload.data(), sizeof(sp));
        auto it = impl->surfaces.find(sp.surface_id);
        if (it == impl->surfaces.end()) break;
        ViewerSurface *vs    = it->second;
        const bool     unset = vs->parent_id && !sp.parent_id;
        vs->parent_id        = sp.parent_id;
        if (unset && vs->toplevel && !vs->hidden) xdg_toplevel_set_parent(vs->toplevel, nullptr);
        if (!vs->hidden) vs_apply_parents(impl, vs);
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_SURFACE_WINDOW_MENU: {
        if (payload.size() < sizeof(xwm_surface_window_menu)) break;
        xwm_surface_window_menu wm;
        memcpy(&wm, payload.data(), sizeof(wm));
        auto it = impl->surfaces.find(wm.surface_id);
        // With our own latest press, as the real compositor requires
        if (it != impl->surfaces.end() && !it->second->hidden && it->second->toplevel &&
            impl->seat && impl->last_input_serial)
            xdg_toplevel_show_window_menu(it->second->toplevel, impl->seat, impl->last_input_serial,
                                          wm.x, wm.y);
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_SURFACE_MINIMIZE: {
        if (payload.size() < sizeof(xwm_surface_minimize)) break;
        xwm_surface_minimize sm;
        memcpy(&sm, payload.data(), sizeof(sm));
        auto it = impl->surfaces.find(sm.surface_id);
        if (it != impl->surfaces.end() && !it->second->hidden && it->second->toplevel)
            xdg_toplevel_set_minimized(it->second->toplevel);
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_FRAME: {
        if (payload.size() < sizeof(xwm_frame)) break;
        xwm_frame fhdr;
        memcpy(&fhdr, payload.data(), sizeof(fhdr));
        if (fhdr.width > MAX_SURFACE_DIMENSION || fhdr.height > MAX_SURFACE_DIMENSION) {
            fprintf(stderr, "xw-view: frame %ux%u exceeds dimension limit, discarding\n",
                    fhdr.width, fhdr.height);
            break;
        }
        // Surfaces excluded by --surface: keep nothing for them.
        if (impl->ignored_surfaces.count(fhdr.surface_id)) break;
        // A FRAME before its SURFACE_NEW only shows up as a window if no
        // filter could have excluded it.
        if (!impl->popups.count(fhdr.surface_id) &&
            !impl->pending_surfaces.count(fhdr.surface_id) &&
            !impl->surfaces.count(fhdr.surface_id) &&
            (!impl->filter_ids.empty() || !impl->filter_pattern.empty()))
            break;
        // Apply the update (full frame or damage rects) to this surface's
        // framebuffer; everything below renders from the whole framebuffer.
        xwm_framebuffer      &fb = impl->framebuffers[fhdr.surface_id];
        std::vector<xwm_rect> rects;
        const char           *err = nullptr;
        if (!xwm_apply_frame(fb, payload.data(), payload.size(), &rects, &err)) {
            fprintf(stderr, "xw-view: bad FRAME for surface %u (%s), discarding\n", fhdr.surface_id,
                    err);
            if (fb.pixels.empty()) impl->framebuffers.erase(fhdr.surface_id);
            break;
        }
        xwm_frame full_hdr        = fhdr;
        full_hdr.encoding         = XWM_ENC_RAW;
        full_hdr.num_rects        = 0;
        full_hdr.pixel_data_bytes = (uint32_t)fb.pixels.size();
        const xwm_frame *fr       = &full_hdr;
        const uint8_t   *pixels   = fb.pixels.data();

        auto pop_it = impl->popups.find(fr->surface_id);
        if (pop_it != impl->popups.end()) {
            popup_render_frame(impl, pop_it->second, fr->width, fr->height, fr->buffer_scale,
                               pixels, &rects);
            break;
        }

        auto pend_it = impl->pending_surfaces.find(fr->surface_id);
        if (pend_it != impl->pending_surfaces.end()) {
            // Not shown yet: the framebuffer keeps its pixels for promotion.
            break;
        }

        auto it = impl->surfaces.find(fr->surface_id);
        if (it == impl->surfaces.end()) {
            xwm_surface_new sn{fr->surface_id, fr->width, fr->height, fr->format};
            auto           *vs = vs_create(impl, sn);
            if (vs) {
                impl->surfaces[fr->surface_id] = vs;
                popup_show_children(impl, fr->surface_id);
                vs_render_frame(impl, vs, *fr, pixels);
            }
        } else {
            vs_render_frame(impl, it->second, *fr, pixels, &rects);
        }
        break;
    }
    case XWM_MSG_SURFACE_RESPONSIVE: {
        if (payload.size() < sizeof(xwm_surface_responsive)) break;
        xwm_surface_responsive r;
        memcpy(&r, payload.data(), sizeof(r));
        if (r.responsive)
            impl->unresponsive.erase(r.surface_id);
        else
            impl->unresponsive.insert(r.surface_id);
        auto it = impl->surfaces.find(r.surface_id);
        if (it != impl->surfaces.end() && !it->second->hidden) {
            vs_apply_title(impl, it->second);
            wl_display_flush(impl->display);
        }
        break;
    }
    case XWM_MSG_SURFACE_TITLE: {
        if (payload.size() < sizeof(xwm_surface_title)) break;
        auto *st      = (const xwm_surface_title *)payload.data();
        auto  pend_it = impl->pending_surfaces.find(st->surface_id);
        if (pend_it != impl->pending_surfaces.end()) {
            pend_it->second.title = st->title;
            picker_refresh(impl->picker);
            if (pending_should_show(impl, pend_it->second)) {
                XWM_LOG_DEBUG << "xw-view: promoting surface id=" << st->surface_id << " title='"
                              << st->title << "'\n";
                vs_promote_pending(impl, pend_it->second);
                impl->pending_surfaces.erase(pend_it);
                picker_refresh(impl->picker);
            }
            break;
        }
        auto it = impl->surfaces.find(st->surface_id);
        if (it != impl->surfaces.end()) {
            it->second->title = st->title;
            if (!it->second->hidden) vs_apply_title(impl, it->second);
            wl_display_flush(impl->display);
            picker_refresh(impl->picker);
        }
        break;
    }
    case XWM_MSG_SURFACE_APP_ID: {
        if (payload.size() < sizeof(xwm_surface_app_id)) break;
        auto *sa      = (const xwm_surface_app_id *)payload.data();
        auto  pend_it = impl->pending_surfaces.find(sa->surface_id);
        if (pend_it != impl->pending_surfaces.end()) {
            pend_it->second.app_id = sa->app_id;
            picker_refresh(impl->picker);
            if (pending_should_show(impl, pend_it->second)) {
                XWM_LOG_DEBUG << "xw-view: promoting surface id=" << sa->surface_id << " app-id='"
                              << sa->app_id << "'\n";
                vs_promote_pending(impl, pend_it->second);
                impl->pending_surfaces.erase(pend_it);
                picker_refresh(impl->picker);
            }
            break;
        }
        auto it = impl->surfaces.find(sa->surface_id);
        if (it != impl->surfaces.end()) {
            it->second->app_id = sa->app_id;
            if (!it->second->hidden && it->second->toplevel)
                xdg_toplevel_set_app_id(it->second->toplevel, sa->app_id);
            wl_display_flush(impl->display);
            picker_refresh(impl->picker);
        }
        break;
    }
    case XWM_MSG_CURSOR: {
        if (payload.size() < sizeof(xwm_cursor)) break;
        auto *chdr = (const xwm_cursor *)payload.data();
        if (chdr->width > 0 && chdr->height > 0) {
            size_t expected_px = (size_t)chdr->width * chdr->height * 4;
            if (payload.size() < sizeof(xwm_cursor) + expected_px) {
                fprintf(stderr, "xw-view: CURSOR payload too short (%zu < %zu), discarding\n",
                        payload.size(), sizeof(xwm_cursor) + expected_px);
                break;
            }
        }
        const uint8_t *pixels = payload.data() + sizeof(xwm_cursor);
        vs_update_cursor(impl, *chdr, pixels);
        break;
    }
    case XWM_MSG_CURSOR_SHAPE: {
        xwm_cursor_shape cs;
        if (payload.size() < sizeof(cs)) break;
        memcpy(&cs, payload.data(), sizeof(cs));
        vs_set_cursor_shape(impl, cs.shape);
        wl_display_flush(impl->display);
        break;
    }

    // --- Clipboard: outgoing (app clipboard → real compositor) ---
    case XWM_MSG_SEL_OFFER: {
        auto mimes = parse_mimes(payload.data(), payload.size());
        XWM_LOG_DEBUG << "xw-view: incoming selection offer (" << mimes.size() << " MIME types)\n";
        vs_set_selection(impl, mimes);
        break;
    }
    case XWM_MSG_SEL_CLEAR: {
        if (impl->sel_source) {
            wl_data_source_destroy(impl->sel_source);
            impl->sel_source = nullptr;
            for (auto &[m, f] : impl->sel_pending_sends) close(f);
            impl->sel_pending_sends.clear();
        }
        if (impl->data_device) wl_data_device_set_selection(impl->data_device, nullptr, 0);
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_SEL_DATA: {
        // Server delivered clipboard data — write to the pending pipe the real
        // compositor gave us via wl_data_source.send.
        if (payload.size() < sizeof(xwm_sel_data_hdr)) break;
        auto          *dhdr     = (const xwm_sel_data_hdr *)payload.data();
        const uint8_t *data_ptr = payload.data() + sizeof(xwm_sel_data_hdr);
        uint32_t       nbytes =
            std::min(dhdr->nbytes, (uint32_t)(payload.size() - sizeof(xwm_sel_data_hdr)));
        for (auto it = impl->sel_pending_sends.begin(); it != impl->sel_pending_sends.end(); ++it) {
            if (it->first == dhdr->mime) {
                write_and_close(it->second, data_ptr, nbytes);
                impl->sel_pending_sends.erase(it);
                break;
            }
        }
        break;
    }

    // --- Clipboard: incoming (real compositor clipboard → app) ---
    case XWM_MSG_SEL_FETCH: {
        // Server wants data from the real compositor's selection.
        if (payload.size() < sizeof(xwm_sel_req)) break;
        auto *req = (const xwm_sel_req *)payload.data();
        if (!impl->incoming_offer) {
            // No offer — respond with empty data
            xwm_sel_data_hdr dhdr{};
            memcpy(dhdr.mime, req->mime, sizeof(dhdr.mime));
            dhdr.mime[sizeof(dhdr.mime) - 1] = '\0';
            dhdr.nbytes                      = 0;
            xwm_send(impl->conn->fd(), XWM_MSG_SEL_FETCHED, &dhdr, sizeof(dhdr));
            break;
        }
        int pipefd[2];
        if (pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) < 0) break;
        // Clear non-blocking on write end (compositor writes to it)
        int fl = fcntl(pipefd[1], F_GETFL, 0);
        if (fl >= 0) fcntl(pipefd[1], F_SETFL, fl & ~O_NONBLOCK);
        wl_data_offer_receive(impl->incoming_offer, req->mime, pipefd[1]);
        close(pipefd[1]);
        wl_display_flush(impl->display);

        start_fetch_read(impl, req->mime, pipefd[0]);
        break;
    }

    // --- DnD: app → real compositor ---
    case XWM_MSG_DND_START: {
        if (payload.size() < sizeof(xwm_dnd_start_hdr)) break;
        auto *dhdr = (const xwm_dnd_start_hdr *)payload.data();
        // Parse MIME list after the header
        const uint8_t           *p   = payload.data() + sizeof(xwm_dnd_start_hdr);
        size_t                   rem = payload.size() - sizeof(xwm_dnd_start_hdr);
        std::vector<std::string> mimes;
        for (uint32_t i = 0; i < dhdr->num_mimes && rem > 0; ++i) {
            size_t l = strnlen((const char *)p, rem);
            mimes.emplace_back((const char *)p, l);
            p += l + 1;
            rem -= std::min(rem, l + 1);
        }
        XWM_LOG_DEBUG << "xw-view: DnD start (" << mimes.size() << " MIME types)\n";
        vs_start_dnd(impl, mimes, dhdr->actions);
        break;
    }
    case XWM_MSG_DND_CANCEL: {
        if (impl->dnd_source) {
            wl_data_source_destroy(impl->dnd_source);
            impl->dnd_source = nullptr;
            for (auto &[m, f] : impl->dnd_pending_sends) close(f);
            impl->dnd_pending_sends.clear();
        }
        break;
    }
    case XWM_MSG_DND_DATA: {
        // Server delivered DnD data — write to the pending pipe.
        if (payload.size() < sizeof(xwm_sel_data_hdr)) break;
        auto          *dhdr     = (const xwm_sel_data_hdr *)payload.data();
        const uint8_t *data_ptr = payload.data() + sizeof(xwm_sel_data_hdr);
        uint32_t       nbytes =
            std::min(dhdr->nbytes, (uint32_t)(payload.size() - sizeof(xwm_sel_data_hdr)));
        for (auto it = impl->dnd_pending_sends.begin(); it != impl->dnd_pending_sends.end(); ++it) {
            if (it->first == dhdr->mime) {
                write_and_close(it->second, data_ptr, nbytes);
                impl->dnd_pending_sends.erase(it);
                break;
            }
        }
        break;
    }

    default:
        primary_selection_handle(impl, hdr.msg_type, payload);
        break;
    }
}

void ViewerDisplay::run(ViewerConnection &conn) { picker_run(impl_->picker, &conn); }
