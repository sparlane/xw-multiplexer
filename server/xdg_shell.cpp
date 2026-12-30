#include "xdg_shell.hpp"
#include "../common/log.hpp"
#include "positioner.hpp"
#include "state.hpp"
#include "seat.hpp"
#include "compositor.hpp"
#include "session.hpp"
#include "decoration.hpp"
#include "../xdg-shell-server.h"
#include <wayland-server.h>
#include <algorithm>
#include <iostream>

// ---------------------------------------------------------------------------
// xdg_positioner — stores the rules; placement is in positioner.cpp
// ---------------------------------------------------------------------------

struct xdg_positioner_data {
    xwm_positioner rules;
    bool           has_size        = false;
    bool           has_anchor_rect = false;
    bool           reactive        = false; // re-placed when the output changes
    // set_parent_size / set_parent_configure: passed to the real compositor
    // for real popups (the server's placement doesn't depend on them)
    int32_t parent_w = 0, parent_h = 0;
    bool    parent_configure = false;
};

static void positioner_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
static void positioner_set_size(wl_client *, wl_resource *res, int32_t w, int32_t h)
{
    if (w <= 0 || h <= 0) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT,
                               "size must be positive (got %dx%d)", w, h);
        return;
    }
    auto *d         = (xdg_positioner_data *)wl_resource_get_user_data(res);
    d->rules.width  = w;
    d->rules.height = h;
    d->has_size     = true;
}
static void positioner_set_anchor_rect(wl_client *, wl_resource *res, int32_t x, int32_t y,
                                       int32_t w, int32_t h)
{
    if (w < 0 || h < 0) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT,
                               "anchor rect size must not be negative (got %dx%d)", w, h);
        return;
    }
    auto *d              = (xdg_positioner_data *)wl_resource_get_user_data(res);
    d->rules.anchor_rect = {x, y, w, h};
    d->has_anchor_rect   = true;
}
static void positioner_set_anchor(wl_client *, wl_resource *res, uint32_t anchor)
{
    if (anchor > XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid anchor %u",
                               anchor);
        return;
    }
    ((xdg_positioner_data *)wl_resource_get_user_data(res))->rules.anchor = anchor;
}
static void positioner_set_gravity(wl_client *, wl_resource *res, uint32_t gravity)
{
    if (gravity > XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid gravity %u",
                               gravity);
        return;
    }
    ((xdg_positioner_data *)wl_resource_get_user_data(res))->rules.gravity = gravity;
}
static void positioner_set_constraint_adjustment(wl_client *, wl_resource *res, uint32_t ca)
{
    ((xdg_positioner_data *)wl_resource_get_user_data(res))->rules.constraint_adjustment = ca;
}
static void positioner_set_offset(wl_client *, wl_resource *res, int32_t x, int32_t y)
{
    auto *d           = (xdg_positioner_data *)wl_resource_get_user_data(res);
    d->rules.offset_x = x;
    d->rules.offset_y = y;
}
static void positioner_set_reactive(wl_client *, wl_resource *res)
{
    ((xdg_positioner_data *)wl_resource_get_user_data(res))->reactive = true;
}
static void positioner_set_parent_size(wl_client *, wl_resource *res, int32_t w, int32_t h)
{
    auto *d     = (xdg_positioner_data *)wl_resource_get_user_data(res);
    d->parent_w = std::max(w, 0);
    d->parent_h = std::max(h, 0);
}
static void positioner_set_parent_configure(wl_client *, wl_resource *res, uint32_t)
{
    ((xdg_positioner_data *)wl_resource_get_user_data(res))->parent_configure = true;
}

static void positioner_resource_destroy(wl_resource *res)
{
    delete (xdg_positioner_data *)wl_resource_get_user_data(res);
}

static const struct xdg_positioner_interface positioner_implementation = {
    .destroy                   = positioner_destroy,
    .set_size                  = positioner_set_size,
    .set_anchor_rect           = positioner_set_anchor_rect,
    .set_anchor                = positioner_set_anchor,
    .set_gravity               = positioner_set_gravity,
    .set_constraint_adjustment = positioner_set_constraint_adjustment,
    .set_offset                = positioner_set_offset,
    .set_reactive              = positioner_set_reactive,
    .set_parent_size           = positioner_set_parent_size,
    .set_parent_configure      = positioner_set_parent_configure,
};

// ---------------------------------------------------------------------------
// xdg_surface data (defined here so xdg_toplevel handlers can access it)
// ---------------------------------------------------------------------------

struct xdg_surface_data {
    wl_resource *surface_res;  // underlying wl_surface
    wl_resource *toplevel_res; // if role is toplevel
    wl_resource *popup_res;    // if role is popup
    xwm_state   *state;
    bool         configured;
    bool         remapping;
    uint32_t     remap_serial;
    // set_window_geometry, applied by the next commit
    bool    geometry_pending = false;
    int32_t pending_gx = 0, pending_gy = 0, pending_gw = 0, pending_gh = 0;
};

// ---------------------------------------------------------------------------
// xdg_toplevel
// ---------------------------------------------------------------------------

struct xdg_toplevel_data {
    wl_resource *toplevel_res;
    wl_resource *xdg_surface_res; // parent xdg_surface
    bool         moving;
    bool         resizing;
    uint32_t     resize_edges;
    // Last configure sent, repeated when the output changes.
    bool                  has_configure = false;
    int32_t               cfg_width     = 0;
    int32_t               cfg_height    = 0;
    std::vector<uint32_t> cfg_states;
    // set_min_size / set_max_size, applied by the next commit
    int32_t pending_min_w = 0, pending_min_h = 0, pending_max_w = 0, pending_max_h = 0;
    // set/unset_maximized and set/unset_fullscreen asked for before viewers
    // had the window (-1: none), passed to the primary viewer when it is
    // announced
    int8_t early_maximized  = -1;
    int8_t early_fullscreen = -1;
    // Its zxdg_toplevel_decoration_v1 (decoration.cpp), if any
    wl_resource *decoration = nullptr;
};

// The output's size in logical (surface) coordinates: at its fractional
// scale, as real compositors present it.
static void output_logical_size(const xwm_state *state, int32_t *w, int32_t *h)
{
    const int64_t s120 = std::max(state->output.scale120, 120);
    *w                 = (int32_t)((int64_t)state->output.width * 120 / s120);
    *h                 = (int32_t)((int64_t)state->output.height * 120 / s120);
}

// Send configure_bounds (v4+) and configure, remember them, then ack-able
// xdg_surface.configure.
static void toplevel_send_full_configure(xwm_state *state, xdg_toplevel_data *d, int32_t width,
                                         int32_t height, const std::vector<uint32_t> &states)
{
    wl_resource *res = d->toplevel_res;
    if (wl_resource_get_version(res) >= XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION) {
        int32_t bw, bh;
        output_logical_size(state, &bw, &bh);
        xdg_toplevel_send_configure_bounds(res, bw, bh);
    }
    struct wl_array arr;
    wl_array_init(&arr);
    for (uint32_t st : states) {
        uint32_t *e = (uint32_t *)wl_array_add(&arr, sizeof(*e));
        if (e) *e = st;
    }
    xdg_toplevel_send_configure(res, width, height, &arr);
    wl_array_release(&arr);
    d->has_configure = true;
    d->cfg_width     = width;
    d->cfg_height    = height;
    d->cfg_states    = states;
    if (d->xdg_surface_res) {
        const auto serial = xwm_next_serial(state);
        auto      *sd     = (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res);
        if (sd->remapping && !sd->remap_serial) sd->remap_serial = serial;
        xdg_surface_send_configure(d->xdg_surface_res, serial);
    }
}

static void toplevel_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
// xdg_toplevel.set_parent: viewers set the same on their real windows.
static void toplevel_set_parent(wl_client *, wl_resource *res, wl_resource *parent)
{
    auto             *d    = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    auto             *sd   = d->xdg_surface_res
                                 ? (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res)
                                 : nullptr;
    xwm_surface_data *surf = xdg_shell_toplevel_surface(res);
    if (!sd || !sd->state || !surf) return;
    xwm_surface_data *psurf = parent ? xdg_shell_toplevel_surface(parent) : nullptr;
    const uint32_t    pid   = psurf ? psurf->id : 0;
    // The parent may not be the toplevel or one of its descendants.
    uint32_t id = pid;
    for (int depth = 0; id && depth < 1000; ++depth) {
        if (id == surf->id) {
            wl_resource_post_error(res, XDG_TOPLEVEL_ERROR_INVALID_PARENT,
                                   "the parent would be a descendant of the toplevel");
            return;
        }
        xwm_surface_data *s = compositor_surface(sd->state, id);
        id                  = s ? s->toplevel_parent : 0;
    }
    if (pid == surf->toplevel_parent) return;
    surf->toplevel_parent = pid;
    XWM_LOG_DEBUG << "xdg_toplevel " << surf->id << ": parent " << pid << std::endl;
    if (surf->announced) session_surface_parent(sd->state, surf);
}

// A toplevel goes: its children get its parent, as the protocol says.
static void toplevel_unparent_children(xwm_state *state, xwm_surface_data *surf)
{
    if (!state || !surf) return;
    xwm_surface_data *child;
    wl_list_for_each(child, &state->surfaces, link)
    {
        if (child->toplevel_parent != surf->id) continue;
        child->toplevel_parent = surf->toplevel_parent;
        if (child->announced) session_surface_parent(state, child);
    }
    surf->toplevel_parent = 0;
}
static void toplevel_set_title(wl_client *, wl_resource *res, const char *title)
{
    auto *d    = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    auto *sd   = d->xdg_surface_res
                     ? (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res)
                     : nullptr;
    auto *surf = sd && sd->surface_res ? surface_data_from_resource(sd->surface_res) : nullptr;
    if (surf) {
        surf->title = title;
        session_surface_set_title(surf->state, surf->id, title);
    }
    XWM_LOG_DEBUG << "xdg_toplevel: title=" << title << std::endl;
}
static void toplevel_set_app_id(wl_client *, wl_resource *res, const char *app_id)
{
    auto *d    = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    auto *sd   = d->xdg_surface_res
                     ? (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res)
                     : nullptr;
    auto *surf = sd && sd->surface_res ? surface_data_from_resource(sd->surface_res) : nullptr;
    if (surf) {
        surf->app_id = app_id;
        session_surface_set_app_id(surf->state, surf->id, app_id);
    }
    XWM_LOG_DEBUG << "xdg_toplevel: app_id=" << app_id << std::endl;
}
// xdg_toplevel.show_window_menu: after a press of the app's, the primary
// viewer (24+) asks its real compositor (x, y are relative to the window
// geometry, which the real window has too).
static void toplevel_show_window_menu(wl_client *client, wl_resource *res, wl_resource *,
                                      uint32_t serial, int32_t x, int32_t y)
{
    auto             *d    = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    auto             *sd   = d->xdg_surface_res
                                 ? (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res)
                                 : nullptr;
    xwm_surface_data *surf = xdg_shell_toplevel_surface(res);
    if (!sd || !sd->state || !surf || !surf->announced) return;
    if (!seat_input_serial_ok(sd->state, client, serial)) return;
    if (session_primary_version(sd->state) >= 24)
        session_surface_window_menu(sd->state, surf->id, x, y);
}

// No real window will answer a state request (no primary viewer): configure
// the app as a compositor would, from its last configure with state `st`
// added (at the output's size) or removed (0x0: the app picks its size).
static void toplevel_configure_locally(xwm_state *state, xdg_toplevel_data *d, uint32_t st, bool on)
{
    std::vector<uint32_t> states = d->cfg_states;
    const bool            had    = std::find(states.begin(), states.end(), st) != states.end();
    states.erase(std::remove(states.begin(), states.end(), st), states.end());
    int32_t w = d->cfg_width, h = d->cfg_height;
    if (on) {
        states.push_back(st);
        output_logical_size(state, &w, &h);
    } else if (had) {
        w = h = 0;
    }
    toplevel_send_full_configure(state, d, w, h, states);
}

static void broadcast_surface_move(wl_resource *xdg_surface_res)
{
    auto *sd = (xdg_surface_data *)wl_resource_get_user_data(xdg_surface_res);
    if (!sd || !sd->surface_res) return;
    if (!sd || !sd->state) return;
    auto *surf = surface_data_from_resource(sd->surface_res);
    if (!surf) return;
    session_surface_move_requested(sd->state, surf->id);
}

static void broadcast_surface_resize(wl_resource *xdg_surface_res, uint32_t edges)
{
    auto *sd = (xdg_surface_data *)wl_resource_get_user_data(xdg_surface_res);
    if (!sd || !sd->surface_res) return;
    if (!sd || !sd->state) return;
    auto *surf = surface_data_from_resource(sd->surface_res);
    if (!surf) return;
    session_surface_resize_requested(sd->state, surf->id, edges);
}

static wl_resource *find_surface_resource_by_id(xwm_state *state, uint32_t surface_id)
{
    xwm_surface_data *surf = compositor_surface(state, surface_id);
    return surf ? surf->self : nullptr;
}

// The first xdg_toplevel version with state s (0: none has it).
static uint32_t toplevel_state_since(uint32_t s)
{
    switch (s) {
    case XDG_TOPLEVEL_STATE_MAXIMIZED:
    case XDG_TOPLEVEL_STATE_FULLSCREEN:
    case XDG_TOPLEVEL_STATE_RESIZING:
    case XDG_TOPLEVEL_STATE_ACTIVATED:
        return 1;
    case XDG_TOPLEVEL_STATE_TILED_LEFT:
    case XDG_TOPLEVEL_STATE_TILED_RIGHT:
    case XDG_TOPLEVEL_STATE_TILED_TOP:
    case XDG_TOPLEVEL_STATE_TILED_BOTTOM:
        return XDG_TOPLEVEL_STATE_TILED_LEFT_SINCE_VERSION;
    case XDG_TOPLEVEL_STATE_SUSPENDED:
        return XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION;
    case XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT:
    case XDG_TOPLEVEL_STATE_CONSTRAINED_RIGHT:
    case XDG_TOPLEVEL_STATE_CONSTRAINED_TOP:
    case XDG_TOPLEVEL_STATE_CONSTRAINED_BOTTOM:
        return XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT_SINCE_VERSION;
    default:
        return 0;
    }
}

// The xdg_surface of a toplevel that viewers know, or nullptr.
static xdg_surface_data *announced_toplevel(xwm_state *state, uint32_t surface_id)
{
    wl_resource *surface_res = find_surface_resource_by_id(state, surface_id);
    if (!surface_res) return nullptr;
    auto *surf_d = surface_data_from_resource(surface_res);
    if (!surf_d || !surf_d->announced || !surf_d->xdg_surface_res) return nullptr;
    auto *xdg_d = (xdg_surface_data *)wl_resource_get_user_data(surf_d->xdg_surface_res);
    return xdg_d && xdg_d->toplevel_res ? xdg_d : nullptr;
}

void xdg_shell_close(struct xwm_state *state, uint32_t surface_id)
{
    if (auto *xdg_d = announced_toplevel(state, surface_id))
        xdg_toplevel_send_close(xdg_d->toplevel_res);
}

void xdg_shell_handle_surface_configure(struct xwm_state *state, uint32_t surface_id,
                                        uint32_t width, uint32_t height,
                                        const std::vector<uint32_t> &states)
{
    auto *xdg_d = announced_toplevel(state, surface_id);
    if (!xdg_d) return;
    auto *td = (xdg_toplevel_data *)wl_resource_get_user_data(xdg_d->toplevel_res);
    if (!td) return;
    // Only states the app's xdg_toplevel version has, each once.
    const uint32_t        ver = (uint32_t)wl_resource_get_version(td->toplevel_res);
    std::vector<uint32_t> st;
    for (uint32_t s : states) {
        const uint32_t since = toplevel_state_since(s);
        if (since && since <= ver && std::find(st.begin(), st.end(), s) == st.end())
            st.push_back(s);
    }
    // Sizes past INT32_MAX would read as negative (a protocol error).
    const int32_t w = (int32_t)std::min<uint32_t>(width, INT32_MAX);
    const int32_t h = (int32_t)std::min<uint32_t>(height, INT32_MAX);
    toplevel_send_full_configure(state, td, w, h, st);
    xdg_d->configured = true;
}

static void toplevel_move(wl_client *client, wl_resource *res, wl_resource *, uint32_t serial)
{
    auto *d  = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    auto *sd = d->xdg_surface_res
                   ? (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res)
                   : nullptr;
    // Must follow a button press that is still held (an implicit grab).
    if (!sd || !sd->state || !seat_grab_serial_ok(sd->state, client, serial)) return;
    // No configure: a move changes neither size nor state, and a 0x0
    // configure would tell the app to pick its own size, undoing a resize
    // (kitty goes back to its initial size).
    d->moving = true;
    if (d->xdg_surface_res) broadcast_surface_move(d->xdg_surface_res);
}

static void toplevel_resize(wl_client *client, wl_resource *res, wl_resource *, uint32_t serial,
                            uint32_t edges)
{
    auto *d  = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    auto *sd = d->xdg_surface_res
                   ? (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res)
                   : nullptr;
    if (!sd || !sd->state || !seat_grab_serial_ok(sd->state, client, serial)) return;
    d->resizing     = true;
    d->resize_edges = edges;
    // No configure here either: the real compositor's configures for the
    // resize (with its size and the resizing state) come back from the
    // viewer as SURFACE_CONFIGURE.
    if (d->xdg_surface_res) broadcast_surface_resize(d->xdg_surface_res, edges);
}

static void toplevel_set_max_size(wl_client *, wl_resource *res, int32_t w, int32_t h)
{
    if (w < 0 || h < 0) {
        wl_resource_post_error(res, XDG_TOPLEVEL_ERROR_INVALID_SIZE, "negative max size");
        return;
    }
    auto *d          = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    d->pending_max_w = w;
    d->pending_max_h = h;
}
static void toplevel_set_min_size(wl_client *, wl_resource *res, int32_t w, int32_t h)
{
    if (w < 0 || h < 0) {
        wl_resource_post_error(res, XDG_TOPLEVEL_ERROR_INVALID_SIZE, "negative min size");
        return;
    }
    auto *d          = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    d->pending_min_w = w;
    d->pending_min_h = h;
}

void xdg_shell_apply_pending(wl_resource *xdg_surface_res)
{
    auto *sd = (xdg_surface_data *)wl_resource_get_user_data(xdg_surface_res);
    if (!sd || !sd->surface_res) return;
    auto *surf = surface_data_from_resource(sd->surface_res);
    if (!surf) return;
    if (sd->geometry_pending) {
        sd->geometry_pending = false;
        surf->wgeom_x        = sd->pending_gx;
        surf->wgeom_y        = sd->pending_gy;
        surf->wgeom_w        = sd->pending_gw;
        surf->wgeom_h        = sd->pending_gh;
    }
    if (!sd->toplevel_res) return;
    auto *d = (xdg_toplevel_data *)wl_resource_get_user_data(sd->toplevel_res);
    if (!d) return;
    // A limit of 0 is none; otherwise min may not exceed max.
    if ((d->pending_max_w && d->pending_min_w > d->pending_max_w) ||
        (d->pending_max_h && d->pending_min_h > d->pending_max_h)) {
        wl_resource_post_error(sd->toplevel_res, XDG_TOPLEVEL_ERROR_INVALID_SIZE,
                               "min size larger than max size");
        return;
    }
    surf->min_w = d->pending_min_w;
    surf->min_h = d->pending_min_h;
    surf->max_w = d->pending_max_w;
    surf->max_h = d->pending_max_h;
}
// Pass a window state request to the primary viewer's real window.
static void toplevel_forward_state(xwm_state *state, uint32_t id, uint32_t st, bool on)
{
    if (st == XDG_TOPLEVEL_STATE_FULLSCREEN)
        session_surface_fullscreen_requested(state, id, on);
    else if (on)
        session_surface_maximize_requested(state, id);
    else
        session_surface_unmaximize_requested(state, id);
}

// set_maximized / set_fullscreen and their unsets (st is the state): the
// primary viewer's real window is asked, and its real compositor's
// configure comes back as SURFACE_CONFIGURE.  No configure of our own: a
// guess (it used to be 0x0 with only the maximized state) would have the
// app draw a frame at the wrong size and without its other states first.
// Asked before viewers have the window, a set waits for its SURFACE_NEW
// (GTK unsets both on every new window: those are dropped).  With no primary viewer, nothing else
// will answer: the server configures the app itself.  A primary viewer too old for fullscreen can't
// make its window fullscreen: the app is configured as it is (the request isn't granted).
static void toplevel_request_state(wl_resource *res, uint32_t st, bool on)
{
    auto *d  = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    auto *sd = d->xdg_surface_res
                   ? (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res)
                   : nullptr;
    if (!sd || !sd->state || !sd->surface_res) return;
    auto *surf = surface_data_from_resource(sd->surface_res);
    if (!surf) return;
    int8_t &early = st == XDG_TOPLEVEL_STATE_FULLSCREEN ? d->early_fullscreen : d->early_maximized;
    const uint32_t primary = session_primary_version(sd->state);
    XWM_LOG_DEBUG << "xdg_toplevel " << surf->id << ": "
                  << (st == XDG_TOPLEVEL_STATE_FULLSCREEN ? "fullscreen" : "maximized") << " " << on
                  << " (primary viewer at " << primary << ")" << std::endl;
    if (primary == 0) {
        early = -1;
        toplevel_configure_locally(sd->state, d, st, on);
        sd->configured = true;
    } else if (st == XDG_TOPLEVEL_STATE_FULLSCREEN && primary < 21) {
        early = -1;
        toplevel_send_full_configure(sd->state, d, d->cfg_width, d->cfg_height, d->cfg_states);
    } else if (!surf->announced) {
        early = on ? 1 : -1; // a new window is neither: an unset is no change
    } else {
        toplevel_forward_state(sd->state, surf->id, st, on);
    }
}
static void toplevel_set_maximized(wl_client *, wl_resource *res)
{
    toplevel_request_state(res, XDG_TOPLEVEL_STATE_MAXIMIZED, true);
}
static void toplevel_unset_maximized(wl_client *, wl_resource *res)
{
    toplevel_request_state(res, XDG_TOPLEVEL_STATE_MAXIMIZED, false);
}
// The output argument is ignored: there is only one.
static void toplevel_set_fullscreen(wl_client *, wl_resource *res, wl_resource *)
{
    toplevel_request_state(res, XDG_TOPLEVEL_STATE_FULLSCREEN, true);
}
static void toplevel_unset_fullscreen(wl_client *, wl_resource *res)
{
    toplevel_request_state(res, XDG_TOPLEVEL_STATE_FULLSCREEN, false);
}
// Minimizing has no configure (and the app can't know it happened): only
// the real window can do it, so without a primary viewer at 21 it is
// ignored, as is a request for a window viewers don't have yet.
static void toplevel_set_minimized(wl_client *, wl_resource *res)
{
    auto *d  = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    auto *sd = d->xdg_surface_res
                   ? (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res)
                   : nullptr;
    if (!sd || !sd->state || !sd->surface_res) return;
    auto *surf = surface_data_from_resource(sd->surface_res);
    if (surf && surf->announced && session_primary_version(sd->state) >= 21)
        session_surface_minimize_requested(sd->state, surf->id);
}

void xdg_shell_surface_announced(struct xwm_surface_data *surf)
{
    if (!surf->xdg_surface_res) return;
    auto *sd = (xdg_surface_data *)wl_resource_get_user_data(surf->xdg_surface_res);
    if (!sd || !sd->toplevel_res || !sd->state) return;
    auto *d = (xdg_toplevel_data *)wl_resource_get_user_data(sd->toplevel_res);
    if (!d) return;
    if (d->early_maximized >= 0)
        toplevel_forward_state(sd->state, surf->id, XDG_TOPLEVEL_STATE_MAXIMIZED,
                               d->early_maximized);
    if (d->early_fullscreen >= 0)
        toplevel_forward_state(sd->state, surf->id, XDG_TOPLEVEL_STATE_FULLSCREEN,
                               d->early_fullscreen);
    d->early_maximized = d->early_fullscreen = -1;
}

struct xwm_surface_data *xdg_shell_toplevel_surface(wl_resource *toplevel)
{
    auto *d  = (xdg_toplevel_data *)wl_resource_get_user_data(toplevel);
    auto *sd = d && d->xdg_surface_res
                   ? (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res)
                   : nullptr;
    return sd && sd->surface_res ? surface_data_from_resource(sd->surface_res) : nullptr;
}
wl_resource *xdg_shell_toplevel_decoration(wl_resource *toplevel)
{
    return ((xdg_toplevel_data *)wl_resource_get_user_data(toplevel))->decoration;
}
void xdg_shell_toplevel_set_decoration(wl_resource *toplevel, wl_resource *deco)
{
    ((xdg_toplevel_data *)wl_resource_get_user_data(toplevel))->decoration = deco;
}
void xdg_shell_toplevel_reconfigure(wl_resource *toplevel)
{
    auto *d  = (xdg_toplevel_data *)wl_resource_get_user_data(toplevel);
    auto *sd = d->xdg_surface_res
                   ? (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res)
                   : nullptr;
    if (!sd || !sd->state) return;
    toplevel_send_full_configure(sd->state, d, d->cfg_width, d->cfg_height, d->cfg_states);
}

static void toplevel_resource_destroy(wl_resource *res)
{
    auto *d = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    if (d->decoration) decoration_toplevel_destroyed(d->decoration);
    if (xwm_surface_data *surf = xdg_shell_toplevel_surface(res))
        toplevel_unparent_children(surf->state, surf);
    if (d->xdg_surface_res) {
        auto *sd = (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res);
        if (sd && sd->toplevel_res == res) sd->toplevel_res = nullptr;
    }
    delete d;
}

static const struct xdg_toplevel_interface toplevel_implementation = {
    .destroy          = toplevel_destroy,
    .set_parent       = toplevel_set_parent,
    .set_title        = toplevel_set_title,
    .set_app_id       = toplevel_set_app_id,
    .show_window_menu = toplevel_show_window_menu,
    .move             = toplevel_move,
    .resize           = toplevel_resize,
    .set_max_size     = toplevel_set_max_size,
    .set_min_size     = toplevel_set_min_size,
    .set_maximized    = toplevel_set_maximized,
    .unset_maximized  = toplevel_unset_maximized,
    .set_fullscreen   = toplevel_set_fullscreen,
    .unset_fullscreen = toplevel_unset_fullscreen,
    .set_minimized    = toplevel_set_minimized,
};

// ---------------------------------------------------------------------------
// xdg_popup
// ---------------------------------------------------------------------------

struct xdg_popup_data {
    wl_resource   *popup_res       = nullptr;
    wl_resource   *xdg_surface_res = nullptr;
    xwm_state     *state           = nullptr;
    xwm_positioner rules;            // from the positioner of get_popup / reposition
    bool           reactive = false; // re-placed when the output or an ancestor popup moves
    int32_t        parent_w = 0, parent_h = 0; // from the positioner (set_parent_size)
    bool           parent_configure = false;   // (set_parent_configure)
    xwm_rect32     geometry;                   // last placed
    xwm_rect32     sent;                       // last configured (sent to the app)

    bool    initial_done = false;       // the initial configure was sent
    bool    dismissed    = false;       // popup_done was sent: nothing more for it
    int64_t place_dx = 0, place_dy = 0; // image offset the pending request was sent with
    bool    want_grab     = false;      // xdg_popup.grab with a valid serial
    bool    viewer_placed = false;      // geometry from the primary viewer's real compositor
    // A placement request to the primary viewer awaiting its answer
    uint32_t                place_token      = 0; // 0: none
    bool                    place_reposition = false;
    uint32_t                reposition_token = 0; // the app's, for repositioned
    struct wl_event_source *place_timer      = nullptr;
};

static void popup_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

// Dismiss a popup once: popup_done can come from a denied grab, a click
// elsewhere and the real compositor, and must reach the app only once.
static void popup_dismiss(xdg_popup_data *d)
{
    if (!d || d->dismissed || !d->popup_res) return;
    d->dismissed = true;
    xdg_popup_send_popup_done(d->popup_res);
}

static void popup_grab(wl_client *client, wl_resource *res, wl_resource * /*seat*/, uint32_t serial)
{
    // The grab itself is implicit: xdg_shell_dismiss_popups handles
    // dismissal for both grabbed and ungrabbed popups.  But it must follow
    // user input; a denied grab dismisses the popup at once (xdg_popup.grab).
    auto *d = (xdg_popup_data *)wl_resource_get_user_data(res);
    if (d && d->state && !seat_input_serial_ok(d->state, client, serial))
        popup_dismiss(d);
    else if (d)
        d->want_grab = true; // the viewer asks its real compositor for one too
}

static bool popup_take_positioner(wl_resource *popup_res, wl_resource *positioner);
static void popup_place(xdg_popup_data *pd);
static void popup_start_placement(xdg_popup_data *pd, bool reposition, uint32_t app_token);

static void popup_reposition(wl_client *, wl_resource *res, wl_resource *positioner, uint32_t token)
{
    auto *d = (xdg_popup_data *)wl_resource_get_user_data(res);
    if (!d->xdg_surface_res) return;                     // its xdg_surface is gone: inert
    if (!popup_take_positioner(res, positioner)) return; // error posted
    popup_start_placement(d, true, token);
}

// Unlink a popup from its xdg_surface: when either is destroyed, whichever
// goes first (a disconnecting client's objects are destroyed in id order, so
// the xdg_surface usually goes first).
static void popup_detach(xdg_popup_data *d)
{
    if (!d || !d->xdg_surface_res) return;
    auto *xdg_d        = (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res);
    d->xdg_surface_res = nullptr;
    if (!xdg_d) return;
    xdg_d->popup_res = nullptr;
    // GTK4 (and other toolkits) keep the wl_surface alive after popup
    // dismissal, only destroying it much later (or reusing it).  We must
    // remove the subsurface from the viewer's scene graph now — waiting
    // for wl_surface.destroy would leave a ghost popup on screen.
    // The role goes even if nothing was shown yet, so a later commit on the
    // surface doesn't show a dismissed popup.
    if (xdg_d->surface_res && d->state) {
        auto *surf = surface_data_from_resource(xdg_d->surface_res);
        if (surf && surf->role == XWM_SURFACE_ROLE_POPUP) {
            if (surf->announced) session_surface_removed(d->state, surf->id);
            // Reset so the surface can be re-announced if reused as a new popup
            surf->announced    = false;
            surf->role         = XWM_SURFACE_ROLE_NONE;
            surf->popup_parent = 0;
        }
    }
}

static void popup_resource_destroy(wl_resource *res)
{
    auto *d = (xdg_popup_data *)wl_resource_get_user_data(res);
    XWM_LOG_DEBUG << "xdg_popup: resource destroyed" << std::endl;
    if (d->place_timer) wl_event_source_remove(d->place_timer);
    popup_detach(d);
    delete d;
}

static const struct xdg_popup_interface popup_implementation = {
    .destroy    = popup_destroy,
    .grab       = popup_grab,
    .reposition = popup_reposition,
};

// ---------------------------------------------------------------------------
// xdg_surface
// ---------------------------------------------------------------------------

static void xdg_surface_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

// What window management the app may offer (xdg_toplevel v5+): only what
// works through the viewer, so apps don't show controls that do nothing.
static void toplevel_send_wm_capabilities(wl_resource *res)
{
    if (wl_resource_get_version(res) < XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) return;
    static const uint32_t caps[] = {
        XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE, XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN,
        XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE, XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU};
    struct wl_array arr;
    wl_array_init(&arr);
    for (uint32_t c : caps) {
        auto *e = (uint32_t *)wl_array_add(&arr, sizeof(c));
        if (e) *e = c;
    }
    xdg_toplevel_send_wm_capabilities(res, &arr);
    wl_array_release(&arr);
}

static void xdg_surface_get_toplevel(wl_client *client, wl_resource *res, uint32_t id)
{
    auto *d = (xdg_surface_data *)wl_resource_get_user_data(res);

    auto *tl_data = new xdg_toplevel_data{}; // has a std::vector: not calloc
    auto *tl_res  = wl_resource_create(client, &xdg_toplevel_interface,
                                       std::min((uint32_t)wl_resource_get_version(res), 6U), id);
    wl_resource_set_implementation(tl_res, &toplevel_implementation, tl_data,
                                   toplevel_resource_destroy);
    tl_data->toplevel_res    = tl_res;
    tl_data->xdg_surface_res = res;
    d->toplevel_res          = tl_res;
    d->remapping             = false;

    // Mark the underlying wl_surface as a toplevel
    if (d->surface_res) {
        auto *surf_d = surface_data_from_resource(d->surface_res);
        if (surf_d) surf_d->role = XWM_SURFACE_ROLE_TOPLEVEL;
    }

    // Configure handshake: width=0,height=0 means the client picks its size
    toplevel_send_wm_capabilities(tl_res);
    toplevel_send_full_configure(d->state, tl_data, 0, 0, {});
    d->configured = true;

    XWM_LOG_DEBUG << "xdg_toplevel: created" << std::endl;

    // Grant keyboard focus to this surface
    if (d->surface_res) seat_set_keyboard_focus(d->state, d->surface_res);
}

// Find a live xdg_wm_base of the client, to post its protocol errors on.
static wl_resource *client_wm_base(wl_client *client)
{
    struct search {
        wl_resource *found = nullptr;
    } s;
    wl_client_for_each_resource(
        client,
        [](wl_resource *r, void *data) -> wl_iterator_result {
            if (strcmp(wl_resource_get_class(r), xdg_wm_base_interface.name) != 0)
                return WL_ITERATOR_CONTINUE;
            static_cast<search *>(data)->found = r;
            return WL_ITERATOR_STOP;
        },
        &s);
    return s.found;
}

static xwm_surface_data *surface_by_id(xwm_state *state, uint32_t id)
{
    return compositor_surface(state, id);
}

// Copy the rules of `positioner` into the popup.  Returns false after
// posting a protocol error if the positioner is incomplete.
static bool popup_take_positioner(wl_resource *popup_res, wl_resource *positioner)
{
    auto *pd  = (xdg_popup_data *)wl_resource_get_user_data(popup_res);
    auto *pos = positioner ? (xdg_positioner_data *)wl_resource_get_user_data(positioner) : nullptr;
    if (!pos || !pos->has_size || !pos->has_anchor_rect) {
        wl_client   *client = wl_resource_get_client(popup_res);
        wl_resource *wm     = client_wm_base(client);
        if (wm)
            wl_resource_post_error(wm, XDG_WM_BASE_ERROR_INVALID_POSITIONER,
                                   "positioner needs a size and an anchor rect");
        else
            wl_client_post_implementation_error(client, "incomplete xdg_positioner");
        return false;
    }
    pd->rules            = pos->rules;
    pd->reactive         = pos->reactive;
    pd->parent_w         = pos->parent_w;
    pd->parent_h         = pos->parent_h;
    pd->parent_configure = pos->parent_configure;
    return true;
}

// Place a popup by its rules and record its position (pd->geometry and the
// surface's popup_x/y).  Positions are relative to the parent's window
// geometry.  The constraint area is the output, with the toplevel at its
// origin: a Wayland client (and so the viewer) can't know where its window
// really is on screen.  Nested popups are offset by their ancestors'
// positions.
static void popup_place(xdg_popup_data *pd)
{
    // Parent's offset from the toplevel: sum of the ancestor popups'
    // positions.  Walked by surface id (bounded, in case surfaces reused out
    // of order form a cycle), so a parent destroyed out of order just ends
    // the chain.
    auto    *xs   = pd->xdg_surface_res
                        ? (xdg_surface_data *)wl_resource_get_user_data(pd->xdg_surface_res)
                        : nullptr;
    auto    *self = xs && xs->surface_res ? surface_data_from_resource(xs->surface_res) : nullptr;
    int64_t  ox = 0, oy = 0;
    uint32_t parent_id = self ? self->popup_parent : 0;
    for (int depth = 0; parent_id != 0 && depth < 64; ++depth) {
        xwm_surface_data *parent = surface_by_id(pd->state, parent_id);
        if (!parent || parent->role != XWM_SURFACE_ROLE_POPUP) break; // reached the toplevel
        ox += parent->popup_x;
        oy += parent->popup_y;
        parent_id = parent->popup_parent;
    }
    int32_t ow, oh;
    output_logical_size(pd->state, &ow, &oh);
    pd->geometry = xwm_positioner_place(pd->rules, xwm_rect64{-ox, -oy, ow, oh});

    if (self) {
        bool moved    = self->popup_x != pd->geometry.x || self->popup_y != pd->geometry.y;
        self->popup_x = pd->geometry.x;
        self->popup_y = pd->geometry.y;
        if (moved && self->announced) session_popup_moved(pd->state, self);
    }
}

// ---------------------------------------------------------------------------
// Placement by the primary viewer's real compositor
// ---------------------------------------------------------------------------
static constexpr int POPUP_PLACE_TIMEOUT_MS = 250;
static uint32_t      next_place_token       = 0;

static xwm_surface_data *popup_surface(xdg_popup_data *pd)
{
    auto *xs = pd->xdg_surface_res
                   ? (xdg_surface_data *)wl_resource_get_user_data(pd->xdg_surface_res)
                   : nullptr;
    return xs && xs->surface_res ? surface_data_from_resource(xs->surface_res) : nullptr;
}

static void popups_reconstrain(xwm_state *state, uint32_t ancestor);

// Send the popup its (new) geometry: repositioned first if this answers a
// reposition, then configure + xdg_surface.configure.  Viewers learn the
// new position (POPUP_POSITION) if it moved.
static void popup_send_geometry(xdg_popup_data *pd, const xwm_rect32 &g, bool reposition,
                                uint32_t app_token)
{
    if (!pd->xdg_surface_res) return;
    pd->geometry = g;
    if (xwm_surface_data *self = popup_surface(pd)) {
        bool moved    = self->popup_x != g.x || self->popup_y != g.y;
        self->popup_x = g.x;
        self->popup_y = g.y;
        if (moved && self->announced) session_popup_moved(pd->state, self);
        // Reactive popups on it are reconstrained (their constraint area is
        // offset by its position; popup_place may have moved it already)
        if (pd->initial_done && (g.x != pd->sent.x || g.y != pd->sent.y))
            popups_reconstrain(pd->state, self->id);
    }
    pd->sent = g;
    if (reposition &&
        wl_resource_get_version(pd->popup_res) >= XDG_POPUP_REPOSITIONED_SINCE_VERSION)
        xdg_popup_send_repositioned(pd->popup_res, app_token);
    xdg_popup_send_configure(pd->popup_res, g.x, g.y, g.w, g.h);
    xdg_surface_send_configure(pd->xdg_surface_res, xwm_next_serial(pd->state));
    pd->initial_done = true;
}

// Stop using a viewer's placement for this popup: viewers drop any real
// popup for it and show it as a subsurface at the server's position (sent
// right after, even if unchanged).
static void popup_place(xdg_popup_data *pd);
static void popup_send_geometry(xdg_popup_data *pd, const xwm_rect32 &g, bool reposition,
                                uint32_t app_token);

static void popup_abandon_viewer(xdg_popup_data *pd)
{
    xwm_surface_data *self = popup_surface(pd);
    pd->viewer_placed      = false;
    if (self) {
        session_popup_abandon(pd->state, self->id);
        if (self->announced) session_popup_moved(pd->state, self);
    }
    // A request still out is answered now, by our own placement (a late
    // answer from the viewer is then stale).
    if (pd->place_token) {
        bool     reposition = pd->place_reposition;
        uint32_t app_token  = pd->reposition_token;
        pd->place_token     = 0;
        if (pd->place_timer) wl_event_source_timer_update(pd->place_timer, 0);
        popup_place(pd);
        popup_send_geometry(pd, pd->geometry, reposition, app_token);
    }
}

static void popup_cancel_request(xdg_popup_data *pd)
{
    pd->place_token = 0;
    if (pd->place_timer) wl_event_source_timer_update(pd->place_timer, 0);
}

// The viewer didn't answer in time: place it ourselves.
static int on_popup_place_timeout(void *data)
{
    auto *pd = (xdg_popup_data *)data;
    if (!pd->place_token) return 0;
    bool     reposition = pd->place_reposition;
    uint32_t app_token  = pd->reposition_token;
    pd->place_token     = 0;
    popup_abandon_viewer(pd); // it may have created a real popup meanwhile
    popup_place(pd);
    popup_send_geometry(pd, pd->geometry, reposition, app_token);
    return 0;
}

// Place a popup (initially or for xdg_popup.reposition): ask the primary
// viewer's real compositor if there is a viewer, else (or when it declines
// or doesn't answer) use the server's own placement.
static void popup_start_placement(xdg_popup_data *pd, bool reposition, uint32_t app_token)
{
    xwm_surface_data *self = popup_surface(pd);
    if (self && self->popup_parent != 0) {
        int64_t dx, dy;
        surface_popup_image_offset(pd->state, self, &dx, &dy);
        auto clamp32 = [](int64_t v) {
            return (int32_t)std::clamp<int64_t>(v, INT32_MIN, INT32_MAX);
        };
        xwm_popup_place m{};
        m.surface_id = self->id;
        m.parent_id  = self->popup_parent;
        m.token      = ++next_place_token ? next_place_token : ++next_place_token;
        m.flags      = (pd->want_grab ? XWM_POPUP_PLACE_GRAB : 0) |
                  (reposition ? XWM_POPUP_PLACE_REPOSITION : 0) |
                  (pd->reactive ? XWM_POPUP_PLACE_REACTIVE : 0) |
                  (pd->parent_configure ? XWM_POPUP_PLACE_PARENT_CONFIGURE : 0);
        m.width                 = pd->rules.width;
        m.height                = pd->rules.height;
        m.anchor_x              = clamp32(pd->rules.anchor_rect.x + dx);
        m.anchor_y              = clamp32(pd->rules.anchor_rect.y + dy);
        m.anchor_w              = pd->rules.anchor_rect.w;
        m.anchor_h              = pd->rules.anchor_rect.h;
        m.anchor                = pd->rules.anchor;
        m.gravity               = pd->rules.gravity;
        m.constraint_adjustment = pd->rules.constraint_adjustment;
        m.offset_x              = pd->rules.offset_x;
        m.offset_y              = pd->rules.offset_y;
        // The fallback must be guaranteed: no timer, no request.
        if (!pd->place_timer)
            pd->place_timer = wl_event_loop_add_timer(wl_display_get_event_loop(pd->state->display),
                                                      on_popup_place_timeout, pd);
        const xwm_popup_place_parent parent{pd->parent_w, pd->parent_h};
        if (pd->place_timer && session_popup_place(pd->state, m, parent)) {
            pd->place_token      = m.token;
            pd->place_reposition = reposition;
            pd->reposition_token = app_token;
            pd->place_dx         = dx; // the answer is in this request's image coordinates
            pd->place_dy         = dy;
            wl_event_source_timer_update(pd->place_timer, POPUP_PLACE_TIMEOUT_MS);
            return;
        }
    }
    pd->place_token   = 0;
    pd->viewer_placed = false;
    popup_place(pd);
    popup_send_geometry(pd, pd->geometry, reposition, app_token);
}

static xdg_popup_data *popup_by_surface_id(xwm_state *state, uint32_t surface_id)
{
    xwm_surface_data *surf = surface_by_id(state, surface_id);
    if (!surf || surf->role != XWM_SURFACE_ROLE_POPUP || !surf->xdg_surface_res) return nullptr;
    auto *xs = (xdg_surface_data *)wl_resource_get_user_data(surf->xdg_surface_res);
    if (!xs || !xs->popup_res) return nullptr;
    return (xdg_popup_data *)wl_resource_get_user_data(xs->popup_res);
}

void xdg_shell_popup_placed(struct xwm_state *state, const xwm_popup_placed *m)
{
    xdg_popup_data *pd = popup_by_surface_id(state, m->surface_id);
    if (!pd || !pd->xdg_surface_res) return;
    const bool answer = m->token != 0 && m->token == pd->place_token;
    if (m->token != 0 && !answer) return; // stale (a newer request is out)
    const bool ok = m->status == XWM_POPUP_PLACED_OK && m->width > 0 && m->height > 0 &&
                    m->width <= 65535 && m->height <= 65535;
    if (answer) {
        bool     reposition = pd->place_reposition;
        uint32_t app_token  = pd->reposition_token;
        popup_cancel_request(pd);
        if (!ok) { // declined: our own placement
            pd->viewer_placed = false;
            popup_place(pd);
            popup_send_geometry(pd, pd->geometry, reposition, app_token);
            return;
        }
        pd->viewer_placed = true;
        const int64_t dx = pd->place_dx, dy = pd->place_dy;
        xwm_rect32    g{(int32_t)std::clamp<int64_t>(m->x - dx, INT32_MIN, INT32_MAX),
                     (int32_t)std::clamp<int64_t>(m->y - dy, INT32_MIN, INT32_MAX), m->width,
                     m->height};
        popup_send_geometry(pd, g, reposition, app_token);
        return;
    }
    // Unsolicited (the real compositor reconstrained a popup it placed):
    // only once configured, and only when something changed.
    if (!ok || !pd->viewer_placed || !pd->initial_done || pd->place_token) return;
    int64_t dx, dy;
    surface_popup_image_offset(state, popup_surface(pd), &dx, &dy);
    xwm_rect32        g{(int32_t)std::clamp<int64_t>(m->x - dx, INT32_MIN, INT32_MAX),
                 (int32_t)std::clamp<int64_t>(m->y - dy, INT32_MIN, INT32_MAX), m->width,
                 m->height};
    const xwm_rect32 &o = pd->geometry;
    if (g.x == o.x && g.y == o.y && g.w == o.w && g.h == o.h) return;
    popup_send_geometry(pd, g, false, 0);
}

void xdg_shell_popup_done(struct xwm_state *state, uint32_t surface_id)
{
    popup_dismiss(popup_by_surface_id(state, surface_id));
}

void xdg_shell_surface_unmapped(xwm_surface_data *surf)
{
    auto *xs = (xdg_surface_data *)wl_resource_get_user_data(surf->xdg_surface_res);
    if (!xs->toplevel_res) return;
    toplevel_unparent_children(xs->state, surf);
    surf->title.clear();
    surf->app_id.clear();
    surf->wgeom_x = surf->wgeom_y = surf->wgeom_w = surf->wgeom_h = 0;
    surf->min_w = surf->min_h = surf->max_w = surf->max_h = 0;
    // Keep the role and decoration resources, discard the old window state.
    auto *td            = (xdg_toplevel_data *)wl_resource_get_user_data(xs->toplevel_res);
    auto *decoration    = td->decoration;
    *td                 = xdg_toplevel_data{};
    td->toplevel_res    = xs->toplevel_res;
    td->xdg_surface_res = surf->xdg_surface_res;
    td->decoration      = decoration;
    xs->configured      = false;
    xs->remapping       = true;
    xs->remap_serial    = 0;
}

bool xdg_shell_buffer_allowed(wl_resource *res)
{
    auto *xs = (xdg_surface_data *)wl_resource_get_user_data(res);
    if (!xs->remapping) return true;
    wl_resource_post_error(res, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                           "buffer before remap configure acknowledgement");
    return false;
}

void xdg_shell_surface_committed(struct wl_resource *xdg_surface_res)
{
    auto *xs = (xdg_surface_data *)wl_resource_get_user_data(xdg_surface_res);
    if (!xs) return;
    if (xs->toplevel_res && xs->remapping && !xs->configured) {
        auto *td = (xdg_toplevel_data *)wl_resource_get_user_data(xs->toplevel_res);
        toplevel_send_full_configure(xs->state, td, 0, 0, {});
        xs->configured = true;
    }
    if (!xs->popup_res) return;
    auto *pd = (xdg_popup_data *)wl_resource_get_user_data(xs->popup_res);
    // The initial commit: now the popup gets its first configure.
    if (pd && !pd->initial_done && !pd->place_token && !pd->dismissed)
        popup_start_placement(pd, false, 0);
}

static void xdg_surface_get_popup(wl_client *client, wl_resource *res, uint32_t id,
                                  wl_resource *parent, wl_resource *positioner)
{
    auto *d = (xdg_surface_data *)wl_resource_get_user_data(res);

    if (parent == res) {
        wl_resource *wm = client_wm_base(client);
        if (wm)
            wl_resource_post_error(wm, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT,
                                   "a popup can't be its own parent");
        else
            wl_client_post_implementation_error(client, "popup parent is itself");
        return;
    }

    auto *pd            = new xdg_popup_data{};
    auto *popup_res     = wl_resource_create(client, &xdg_popup_interface,
                                             std::min((uint32_t)wl_resource_get_version(res), 6U), id);
    pd->popup_res       = popup_res;
    pd->xdg_surface_res = res;
    pd->state           = d->state;
    wl_resource_set_implementation(popup_res, &popup_implementation, pd, popup_resource_destroy);
    d->popup_res = popup_res;

    // Mark the underlying wl_surface as a popup of its parent
    if (d->surface_res) {
        if (auto *surf_d = surface_data_from_resource(d->surface_res)) {
            surf_d->role                = XWM_SURFACE_ROLE_POPUP;
            surf_d->popup_geom_relative = true;
            surf_d->popup_parent        = 0;
            if (parent) {
                auto *parent_xdg     = (xdg_surface_data *)wl_resource_get_user_data(parent);
                auto *parent_surf    = parent_xdg && parent_xdg->surface_res
                                           ? surface_data_from_resource(parent_xdg->surface_res)
                                           : nullptr;
                surf_d->popup_parent = parent_surf ? parent_surf->id : 0;
            }
        }
    }

    if (!popup_take_positioner(popup_res, positioner)) return; // error posted
    // The initial configure follows the surface's initial commit (by then
    // a grab request is known too): xdg_shell_surface_committed.
}

static void xdg_surface_set_window_geometry(wl_client *, wl_resource *res, int32_t x, int32_t y,
                                            int32_t w, int32_t h)
{
    if (w <= 0 || h <= 0) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_INVALID_SIZE,
                               "window geometry size must be positive (got %dx%d)", w, h);
        return;
    }
    // Double-buffered: applied by the next commit (xdg_shell_apply_pending).
    auto *d = (xdg_surface_data *)wl_resource_get_user_data(res);
    if (d) {
        d->geometry_pending = true;
        d->pending_gx       = x;
        d->pending_gy       = y;
        d->pending_gw       = w;
        d->pending_gh       = h;
    }
    XWM_LOG_DEBUG << "xdg_surface.set_window_geometry " << x << "," << y << " " << w << "x" << h
                  << std::endl;
}

static void xdg_surface_ack_configure(wl_client *, wl_resource *res, uint32_t serial)
{
    auto *xs = (xdg_surface_data *)wl_resource_get_user_data(res);
    if (xs->remapping && xs->configured && (int32_t)(serial - xs->remap_serial) >= 0) {
        xs->remapping = false;
        if (xs->surface_res) seat_set_keyboard_focus(xs->state, xs->surface_res);
    }
    XWM_LOG_DEBUG << "xdg_surface.ack_configure serial=" << serial << std::endl;
}

static void xdg_surface_resource_destroy(wl_resource *res)
{
    auto *d = (xdg_surface_data *)wl_resource_get_user_data(res);
    // Its role object or wl_surface may outlive it (destruction order on
    // disconnect, or a misbehaving client): leave them no dangling pointer.
    if (d->popup_res) popup_detach((xdg_popup_data *)wl_resource_get_user_data(d->popup_res));
    if (d->toplevel_res) {
        auto *td = (xdg_toplevel_data *)wl_resource_get_user_data(d->toplevel_res);
        if (td) td->xdg_surface_res = nullptr;
    }
    if (d->surface_res) {
        auto *surf = surface_data_from_resource(d->surface_res);
        if (surf && surf->xdg_surface_res == res) surf->xdg_surface_res = nullptr;
    }
    free(d);
}

void xdg_shell_surface_destroyed(wl_resource *xdg_surface_res)
{
    auto *d = (xdg_surface_data *)wl_resource_get_user_data(xdg_surface_res);
    if (!d) return;
    // (A disconnecting client's wl_surface goes before its toplevel.)
    if (d->toplevel_res && d->surface_res && d->state)
        toplevel_unparent_children(d->state, surface_data_from_resource(d->surface_res));
    d->surface_res = nullptr;
}

static const struct xdg_surface_interface xdg_surface_implementation = {
    .destroy             = xdg_surface_destroy,
    .get_toplevel        = xdg_surface_get_toplevel,
    .get_popup           = xdg_surface_get_popup,
    .set_window_geometry = xdg_surface_set_window_geometry,
    .ack_configure       = xdg_surface_ack_configure,
};

// ---------------------------------------------------------------------------
// xdg_wm_base
// ---------------------------------------------------------------------------

// An xdg_wm_base (its resource's user data).
struct xwm_wm_base {
    xwm_state     *state;
    wl_resource   *res;
    struct wl_list link; // state->wm_bases
    uint32_t       ping_serial  = 0;
    bool           waiting      = false; // a ping is out
    bool           unresponsive = false;
};

static void wm_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void wm_create_positioner(wl_client *client, wl_resource *res, uint32_t id)
{
    auto *d = new xdg_positioner_data{};
    auto *r = wl_resource_create(client, &xdg_positioner_interface,
                                 std::min((uint32_t)wl_resource_get_version(res), 6U), id);
    wl_resource_set_implementation(r, &positioner_implementation, d, positioner_resource_destroy);
}

static void wm_get_xdg_surface(wl_client *client, wl_resource *res, uint32_t id,
                               wl_resource *surface)
{
    if (wl_resource_get_client(surface) != client) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE,
                               "surface belongs to another client");
        return;
    }

    xwm_state *state = ((xwm_wm_base *)wl_resource_get_user_data(res))->state;

    auto *d        = (xdg_surface_data *)calloc(1, sizeof(xdg_surface_data));
    d->surface_res = surface;
    d->state       = state;

    auto *r = wl_resource_create(client, &xdg_surface_interface,
                                 std::min((uint32_t)wl_resource_get_version(res), 6U), id);
    wl_resource_set_implementation(r, &xdg_surface_implementation, d, xdg_surface_resource_destroy);

    if (d->surface_res) {
        auto *surf_d = surface_data_from_resource(d->surface_res);
        if (surf_d) surf_d->xdg_surface_res = r;
    }

    XWM_LOG_DEBUG << "xdg_wm_base: get_xdg_surface" << std::endl;
}

// ---------------------------------------------------------------------------
// Liveness: every xdg_wm_base is pinged each ping interval.  A client that
// hasn't answered by the next tick is unresponsive, and viewers are told for
// each of its toplevels (SURFACE_RESPONSIVE) until it answers.  It is not
// disconnected: an app may be busy for a while and recover, and keeping
// apps alive is what the session is for.
// ---------------------------------------------------------------------------

bool xdg_shell_client_responsive(xwm_state *state, wl_client *client)
{
    xwm_wm_base *b;
    wl_list_for_each(b, &state->wm_bases, link)
    {
        if (wl_resource_get_client(b->res) == client && b->unresponsive) return false;
    }
    return true;
}

// Tell viewers about each toplevel of the client (one with several
// xdg_wm_base is unresponsive while any of them is).
static void client_responsiveness_changed(xwm_state *state, wl_client *client)
{
    const bool        ok = xdg_shell_client_responsive(state, client);
    xwm_surface_data *surf;
    wl_list_for_each(surf, &state->surfaces, link)
    {
        if (surf->role == XWM_SURFACE_ROLE_TOPLEVEL && surf->announced &&
            wl_resource_get_client(surf->self) == client)
            session_surface_responsive(state, surf->id, ok);
    }
    XWM_LOG_INFO << "xdg_wm_base: client " << (ok ? "responsive again" : "not responding")
                 << std::endl;
}

static int on_ping_timer(void *data)
{
    auto        *state = (xwm_state *)data;
    xwm_wm_base *b;
    wl_list_for_each(b, &state->wm_bases, link)
    {
        if (b->waiting) {
            if (!b->unresponsive) {
                b->unresponsive = true;
                client_responsiveness_changed(state, wl_resource_get_client(b->res));
            }
            continue; // one ping out at a time
        }
        b->ping_serial = xwm_next_serial(state);
        b->waiting     = true;
        xdg_wm_base_send_ping(b->res, b->ping_serial);
    }
    wl_event_source_timer_update(state->ping_timer, state->ping_interval_ms);
    return 0;
}

static void wm_pong(wl_client *client, wl_resource *res, uint32_t serial)
{
    auto *b = (xwm_wm_base *)wl_resource_get_user_data(res);
    if (!b->waiting || serial != b->ping_serial) return; // stale or made up
    b->waiting = false;
    if (b->unresponsive) {
        b->unresponsive = false;
        client_responsiveness_changed(b->state, client);
    }
}

static void wm_base_resource_destroy(wl_resource *res)
{
    auto *b = (xwm_wm_base *)wl_resource_get_user_data(res);
    wl_list_remove(&b->link);
    delete b;
}

static const struct xdg_wm_base_interface wm_implementation = {
    .destroy           = wm_destroy,
    .create_positioner = wm_create_positioner,
    .get_xdg_surface   = wm_get_xdg_surface,
    .pong              = wm_pong,
};

static void xdg_wm_base_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    xwm_state *state = (xwm_state *)data;

    uint32_t v   = std::min(version, 6u);
    auto    *res = wl_resource_create(client, &xdg_wm_base_interface, v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto *b  = new xwm_wm_base{};
    b->state = state;
    b->res   = res;
    wl_list_insert(&state->wm_bases, &b->link);
    wl_resource_set_implementation(res, &wm_implementation, b, wm_base_resource_destroy);

    XWM_LOG_DEBUG << "xdg_wm_base: bound version=" << v << std::endl;
}

void xdg_shell_global_create(struct xwm_state *state)
{
    wl_list_init(&state->wm_bases);
    wl_global_create(state->display, &xdg_wm_base_interface, 6, state, xdg_wm_base_bind);

    if (const char *iv = getenv("XWM_PING_INTERVAL_MS")) {
        char *end = nullptr;
        long  ms  = strtol(iv, &end, 10);
        if (end != iv && *end == '\0' && ms >= 10 && ms <= 600000)
            state->ping_interval_ms = (int)ms;
        else
            fprintf(stderr, "xdg_shell: ignoring invalid XWM_PING_INTERVAL_MS=%s\n", iv);
    }
    state->ping_timer =
        wl_event_loop_add_timer(wl_display_get_event_loop(state->display), on_ping_timer, state);
    if (state->ping_timer) wl_event_source_timer_update(state->ping_timer, state->ping_interval_ms);
}

void xdg_shell_destroy(struct xwm_state *state)
{
    if (state->ping_timer) wl_event_source_remove(state->ping_timer);
    state->ping_timer = nullptr;
}

// A click: every popup other than the clicked surface is dismissed.
void xdg_shell_dismiss_popups(struct xwm_state *state, uint32_t clicked_surface_id)
{
    xwm_surface_data *surf;
    wl_list_for_each(surf, &state->surfaces, link)
    {
        if (surf->role != XWM_SURFACE_ROLE_POPUP || !surf->xdg_surface_res ||
            surf->id == clicked_surface_id)
            continue;
        auto *xdg_d = (xdg_surface_data *)wl_resource_get_user_data(surf->xdg_surface_res);
        if (!xdg_d || !xdg_d->popup_res) continue;
        XWM_LOG_DEBUG << "xdg_popup: click on surface " << clicked_surface_id << " dismisses "
                      << surf->id << std::endl;
        popup_dismiss((xdg_popup_data *)wl_resource_get_user_data(xdg_d->popup_res));
    }
}

void xdg_shell_output_changed(struct xwm_state *state)
{
    // New bounds: repeat each toplevel's last configure with them.
    xwm_surface_data *surf;
    wl_list_for_each(surf, &state->surfaces, link)
    {
        if (!surf->xdg_surface_res) continue;
        auto *sd = (xdg_surface_data *)wl_resource_get_user_data(surf->xdg_surface_res);
        if (!sd || !sd->toplevel_res || !sd->configured) continue;
        auto *td = (xdg_toplevel_data *)wl_resource_get_user_data(sd->toplevel_res);
        if (!td || !td->has_configure) continue;
        std::vector<uint32_t> st = td->cfg_states; // copy: the call overwrites them
        toplevel_send_full_configure(state, td, td->cfg_width, td->cfg_height, st);
    }

    // Reactive popups are reconstrained against the new output.
    popups_reconstrain(state, 0);
}

// Is `ancestor` a parent (or further up) of popup surf?
static bool popup_has_ancestor(xwm_state *state, const xwm_surface_data *surf, uint32_t ancestor)
{
    uint32_t id = surf->popup_parent;
    for (int depth = 0; id && depth < 64; ++depth) {
        if (id == ancestor) return true;
        xwm_surface_data *p = surface_by_id(state, id);
        if (!p || p->role != XWM_SURFACE_ROLE_POPUP) return false;
        id = p->popup_parent;
    }
    return false;
}

// Reconstrain the reactive popups the server placed (below popup
// `ancestor`, or all for 0): one whose geometry changes gets configure +
// xdg_surface.configure.  (Surfaces are listed in creation order, so parents
// usually go first.)  The real compositor reconstrains popups it placed.
static void popups_reconstrain(xwm_state *state, uint32_t ancestor)
{
    xwm_surface_data *surf;
    wl_list_for_each(surf, &state->surfaces, link)
    {
        if (surf->role != XWM_SURFACE_ROLE_POPUP || !surf->xdg_surface_res) continue;
        auto *sd = (xdg_surface_data *)wl_resource_get_user_data(surf->xdg_surface_res);
        if (!sd || !sd->popup_res) continue;
        auto *pd = (xdg_popup_data *)wl_resource_get_user_data(sd->popup_res);
        if (!pd || !pd->reactive || pd->viewer_placed || !pd->initial_done || pd->dismissed)
            continue;
        if (ancestor && !popup_has_ancestor(state, surf, ancestor)) continue;
        const xwm_rect32 old = pd->geometry;
        popup_place(pd);
        const xwm_rect32 &g = pd->geometry;
        if (g.x == old.x && g.y == old.y && g.w == old.w && g.h == old.h) continue;
        pd->sent = g;
        xdg_popup_send_configure(pd->popup_res, g.x, g.y, g.w, g.h);
        xdg_surface_send_configure(surf->xdg_surface_res, xwm_next_serial(state));
    }
}

void xdg_shell_primary_changed(struct xwm_state *state)
{
    // Popups placed by the old primary's compositor: the new primary has no
    // real popup for them.  Keep their geometry, and show them as
    // subsurfaces everywhere from now on (pending requests to the old
    // primary fall back on their timeout).
    xwm_surface_data *surf;
    wl_list_for_each(surf, &state->surfaces, link)
    {
        if (xdg_popup_data *pd = surf->role == XWM_SURFACE_ROLE_POPUP
                                     ? popup_by_surface_id(state, surf->id)
                                     : nullptr) {
            if (pd->viewer_placed) popup_abandon_viewer(pd);
        }
    }
}

void xdg_shell_popup_parent_moved(struct xwm_state *state, xwm_surface_data *child)
{
    // The parent's image moved under a popup: a real popup stays where the
    // real compositor put it relative to the parent surface, which no
    // longer matches; the server takes over (and sends the position).
    xdg_popup_data *pd =
        child->role == XWM_SURFACE_ROLE_POPUP ? popup_by_surface_id(state, child->id) : nullptr;
    if (pd && pd->viewer_placed)
        popup_abandon_viewer(pd);
    else
        session_popup_moved(state, child);
}
