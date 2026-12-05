#include "xdg_shell.hpp"
#include "state.hpp"
#include "seat.hpp"
#include "compositor.hpp"
#include "session.hpp"
#include "../xdg-shell-server.h"
#include <wayland-server.h>
#include <algorithm>
#include <iostream>

// ---------------------------------------------------------------------------
// xdg_positioner — stores geometry values, no computation yet
// ---------------------------------------------------------------------------

struct xdg_positioner_data {
    int32_t  width, height;
    int32_t  anchor_rect_x, anchor_rect_y, anchor_rect_w, anchor_rect_h;
    uint32_t anchor, gravity, constraint_adjustment;
    int32_t  offset_x, offset_y;
};

static void positioner_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
static void positioner_set_size(wl_client *, wl_resource *res, int32_t w, int32_t h)
{
    auto *d   = (xdg_positioner_data *)wl_resource_get_user_data(res);
    d->width  = w;
    d->height = h;
}
static void positioner_set_anchor_rect(wl_client *, wl_resource *res, int32_t x, int32_t y,
                                       int32_t w, int32_t h)
{
    auto *d          = (xdg_positioner_data *)wl_resource_get_user_data(res);
    d->anchor_rect_x = x;
    d->anchor_rect_y = y;
    d->anchor_rect_w = w;
    d->anchor_rect_h = h;
}
static void positioner_set_anchor(wl_client *, wl_resource *res, uint32_t anchor)
{
    ((xdg_positioner_data *)wl_resource_get_user_data(res))->anchor = anchor;
}
static void positioner_set_gravity(wl_client *, wl_resource *res, uint32_t gravity)
{
    ((xdg_positioner_data *)wl_resource_get_user_data(res))->gravity = gravity;
}
static void positioner_set_constraint_adjustment(wl_client *, wl_resource *res, uint32_t ca)
{
    ((xdg_positioner_data *)wl_resource_get_user_data(res))->constraint_adjustment = ca;
}
static void positioner_set_offset(wl_client *, wl_resource *res, int32_t x, int32_t y)
{
    auto *d     = (xdg_positioner_data *)wl_resource_get_user_data(res);
    d->offset_x = x;
    d->offset_y = y;
}
static void positioner_set_reactive(wl_client *, wl_resource *) {}
static void positioner_set_parent_size(wl_client *, wl_resource *, int32_t, int32_t) {}
static void positioner_set_parent_configure(wl_client *, wl_resource *, uint32_t) {}

static void positioner_resource_destroy(wl_resource *res) { free(wl_resource_get_user_data(res)); }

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
};

// The output's size in logical (surface) coordinates.
static void output_logical_size(const xwm_state *state, int32_t *w, int32_t *h)
{
    int32_t scale = std::max(state->output.scale, 1);
    *w            = state->output.width / scale;
    *h            = state->output.height / scale;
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
    if (d->xdg_surface_res) xdg_surface_send_configure(d->xdg_surface_res, xwm_next_serial(state));
}

static void toplevel_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
static void toplevel_set_parent(wl_client *, wl_resource *, wl_resource *) {}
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
    std::cout << "xdg_toplevel: title=" << title << std::endl;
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
    std::cout << "xdg_toplevel: app_id=" << app_id << std::endl;
}
static void toplevel_show_window_menu(wl_client *, wl_resource *, wl_resource *, uint32_t, int32_t,
                                      int32_t)
{
}

static void send_toplevel_configure(wl_resource *res, int32_t width, int32_t height,
                                    uint32_t states)
{
    auto *d = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    if (!d->xdg_surface_res) return;
    auto *sd = (xdg_surface_data *)wl_resource_get_user_data(d->xdg_surface_res);
    if (!sd || !sd->state) return;
    std::vector<uint32_t> st;
    if (states != 0) st.push_back(states);
    toplevel_send_full_configure(sd->state, d, width, height, st);
    sd->configured = true;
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

static void broadcast_surface_maximize(wl_resource *xdg_surface_res)
{
    auto *sd = (xdg_surface_data *)wl_resource_get_user_data(xdg_surface_res);
    if (!sd || !sd->surface_res) return;
    if (!sd || !sd->state) return;
    auto *surf = surface_data_from_resource(sd->surface_res);
    if (!surf) return;
    session_surface_maximize_requested(sd->state, surf->id);
}

static wl_resource *find_surface_resource_by_id(xwm_state *state, uint32_t surface_id)
{
    xwm_surface_data *surf;
    wl_list_for_each(surf, &state->surfaces, link)
    {
        if (surf->id == surface_id) return surf->self;
    }
    return nullptr;
}

static void broadcast_surface_unmaximize(wl_resource *xdg_surface_res)
{
    auto *sd = (xdg_surface_data *)wl_resource_get_user_data(xdg_surface_res);
    if (!sd || !sd->surface_res) return;
    if (!sd || !sd->state) return;
    auto *surf = surface_data_from_resource(sd->surface_res);
    if (!surf) return;
    session_surface_unmaximize_requested(sd->state, surf->id);
}

void xdg_shell_handle_surface_configure(struct xwm_state *state, const xwm_surface_configure *msg)
{
    wl_resource *surface_res = find_surface_resource_by_id(state, msg->surface_id);
    if (!surface_res) return;
    auto *surf_d = surface_data_from_resource(surface_res);
    if (!surf_d || !surf_d->xdg_surface_res) return;
    auto *xdg_d = (xdg_surface_data *)wl_resource_get_user_data(surf_d->xdg_surface_res);
    if (!xdg_d || !xdg_d->toplevel_res) return;
    auto *td = (xdg_toplevel_data *)wl_resource_get_user_data(xdg_d->toplevel_res);
    if (!td) return;
    std::vector<uint32_t> st;
    if (msg->state != 0) st.push_back(msg->state);
    toplevel_send_full_configure(state, td, (int32_t)msg->width, (int32_t)msg->height, st);
    xdg_d->configured = true;
}

static void toplevel_move(wl_client *, wl_resource *res, wl_resource *, uint32_t /*serial*/)
{
    auto *d   = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    d->moving = true;
    send_toplevel_configure(res, 0, 0, 0);
    if (d->xdg_surface_res) broadcast_surface_move(d->xdg_surface_res);
}

static void toplevel_resize(wl_client *, wl_resource *res, wl_resource *, uint32_t /*serial*/,
                            uint32_t edges)
{
    auto *d         = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    d->resizing     = true;
    d->resize_edges = edges;
    send_toplevel_configure(res, 0, 0, XDG_TOPLEVEL_STATE_RESIZING);
    if (d->xdg_surface_res) broadcast_surface_resize(d->xdg_surface_res, edges);
}

static void toplevel_set_max_size(wl_client *, wl_resource *, int32_t, int32_t) {}
static void toplevel_set_min_size(wl_client *, wl_resource *, int32_t, int32_t) {}
static void toplevel_set_maximized(wl_client *, wl_resource *res)
{
    auto *d = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    send_toplevel_configure(res, 0, 0, XDG_TOPLEVEL_STATE_MAXIMIZED);
    if (d->xdg_surface_res) broadcast_surface_maximize(d->xdg_surface_res);
}
static void toplevel_unset_maximized(wl_client *, wl_resource *res)
{
    auto *d = (xdg_toplevel_data *)wl_resource_get_user_data(res);
    send_toplevel_configure(res, 0, 0, 0);
    if (d->xdg_surface_res) broadcast_surface_unmaximize(d->xdg_surface_res);
}
static void toplevel_set_fullscreen(wl_client *, wl_resource *, wl_resource *) {}
static void toplevel_unset_fullscreen(wl_client *, wl_resource *) {}
static void toplevel_set_minimized(wl_client *, wl_resource *) {}

static void toplevel_resource_destroy(wl_resource *res)
{
    auto *d = (xdg_toplevel_data *)wl_resource_get_user_data(res);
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
    wl_resource *popup_res;
    wl_resource *xdg_surface_res;
    xwm_state   *state;
};

static void popup_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void popup_grab(wl_client *, wl_resource *, wl_resource * /*seat*/, uint32_t /*serial*/)
{
    // Grab is tracked implicitly via xdg_surface_data::popup_res.
    // xdg_shell_dismiss_popups handles dismissal for both grabbed and ungrabbed popups.
}

static void popup_reposition(wl_client *, wl_resource *res, wl_resource * /*positioner*/,
                             uint32_t token)
{
    auto *d = (xdg_popup_data *)wl_resource_get_user_data(res);
    if (!d->xdg_surface_res) return; // its xdg_surface is gone: inert
    // Acknowledge the reposition request
    if (wl_resource_get_version(res) >= 3) xdg_popup_send_repositioned(res, token);
    uint32_t serial = xwm_next_serial(d->state);
    xdg_surface_send_configure(d->xdg_surface_res, serial);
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
    if (xdg_d->surface_res && d->state) {
        auto *surf = surface_data_from_resource(xdg_d->surface_res);
        if (surf && surf->announced) {
            session_surface_removed(d->state, surf->id);
            // Reset so the surface can be re-announced if reused as a new popup
            surf->announced = false;
            surf->role      = XWM_SURFACE_ROLE_NONE;
        }
    }
}

static void popup_resource_destroy(wl_resource *res)
{
    auto *d = (xdg_popup_data *)wl_resource_get_user_data(res);
    std::cout << "xdg_popup: resource destroyed" << std::endl;
    popup_detach(d);
    free(d);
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

    // Mark the underlying wl_surface as a toplevel
    if (d->surface_res) {
        auto *surf_d = surface_data_from_resource(d->surface_res);
        if (surf_d) surf_d->role = XWM_SURFACE_ROLE_TOPLEVEL;
    }

    // Configure handshake: width=0,height=0 means the client picks its size
    toplevel_send_full_configure(d->state, tl_data, 0, 0, {});
    d->configured = true;

    std::cout << "xdg_toplevel: created" << std::endl;

    // Grant keyboard focus to this surface
    if (d->surface_res) seat_set_keyboard_focus(d->state, d->surface_res);
}

// Flip the X component of an xdg_positioner anchor or gravity enum value.
// LEFT↔RIGHT; top/bottom-only and NONE are unchanged.
static uint32_t flip_x(uint32_t v)
{
    switch (v) {
    case XDG_POSITIONER_ANCHOR_LEFT:
        return XDG_POSITIONER_ANCHOR_RIGHT;
    case XDG_POSITIONER_ANCHOR_RIGHT:
        return XDG_POSITIONER_ANCHOR_LEFT;
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:
        return XDG_POSITIONER_ANCHOR_TOP_RIGHT;
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
        return XDG_POSITIONER_ANCHOR_TOP_LEFT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
        return XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
        return XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    default:
        return v;
    }
}

// Flip the Y component of an xdg_positioner anchor or gravity enum value.
// TOP↔BOTTOM; left/right-only and NONE are unchanged.
static uint32_t flip_y(uint32_t v)
{
    switch (v) {
    case XDG_POSITIONER_ANCHOR_TOP:
        return XDG_POSITIONER_ANCHOR_BOTTOM;
    case XDG_POSITIONER_ANCHOR_BOTTOM:
        return XDG_POSITIONER_ANCHOR_TOP;
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:
        return XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
        return XDG_POSITIONER_ANCHOR_TOP_LEFT;
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
        return XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
        return XDG_POSITIONER_ANCHOR_TOP_RIGHT;
    default:
        return v;
    }
}

// Compute popup top-left position from an xdg_positioner per the XDG Shell spec.
// Returns the position relative to the parent surface's content area.
static void positioner_compute_geometry(const xdg_positioner_data *pd, int32_t *out_x,
                                        int32_t *out_y)
{
    // Step 1: anchor point within the anchor rect
    int32_t ax, ay;

    switch (pd->anchor) {
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:
        ax = pd->anchor_rect_x;
        ay = pd->anchor_rect_y;
        break;
    case XDG_POSITIONER_ANCHOR_TOP:
        ax = pd->anchor_rect_x + pd->anchor_rect_w / 2;
        ay = pd->anchor_rect_y;
        break;
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
        ax = pd->anchor_rect_x + pd->anchor_rect_w;
        ay = pd->anchor_rect_y;
        break;
    case XDG_POSITIONER_ANCHOR_LEFT:
        ax = pd->anchor_rect_x;
        ay = pd->anchor_rect_y + pd->anchor_rect_h / 2;
        break;
    case XDG_POSITIONER_ANCHOR_RIGHT:
        ax = pd->anchor_rect_x + pd->anchor_rect_w;
        ay = pd->anchor_rect_y + pd->anchor_rect_h / 2;
        break;
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
        ax = pd->anchor_rect_x;
        ay = pd->anchor_rect_y + pd->anchor_rect_h;
        break;
    case XDG_POSITIONER_ANCHOR_BOTTOM:
        ax = pd->anchor_rect_x + pd->anchor_rect_w / 2;
        ay = pd->anchor_rect_y + pd->anchor_rect_h;
        break;
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
        ax = pd->anchor_rect_x + pd->anchor_rect_w;
        ay = pd->anchor_rect_y + pd->anchor_rect_h;
        break;
    default: // NONE
        ax = pd->anchor_rect_x + pd->anchor_rect_w / 2;
        ay = pd->anchor_rect_y + pd->anchor_rect_h / 2;
        break;
    }

    // Step 2: apply offset
    ax += pd->offset_x;
    ay += pd->offset_y;

    // Step 3: gravity determines which corner of the popup is pinned to the anchor point
    int32_t px, py;

    switch (pd->gravity) {
    case XDG_POSITIONER_GRAVITY_TOP_LEFT:
        px = ax - pd->width;
        py = ay - pd->height;
        break;
    case XDG_POSITIONER_GRAVITY_TOP:
        px = ax - pd->width / 2;
        py = ay - pd->height;
        break;
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
        px = ax;
        py = ay - pd->height;
        break;
    case XDG_POSITIONER_GRAVITY_LEFT:
        px = ax - pd->width;
        py = ay - pd->height / 2;
        break;
    case XDG_POSITIONER_GRAVITY_RIGHT:
        px = ax;
        py = ay - pd->height / 2;
        break;
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
        px = ax - pd->width;
        py = ay;
        break;
    case XDG_POSITIONER_GRAVITY_BOTTOM:
        px = ax - pd->width / 2;
        py = ay;
        break;
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT:
        px = ax;
        py = ay;
        break;
    default: // NONE
        px = ax - pd->width / 2;
        py = ay - pd->height / 2;
        break;
    }

    *out_x = px;
    *out_y = py;
}

static void xdg_surface_get_popup(wl_client *client, wl_resource *res, uint32_t id,
                                  wl_resource *parent, wl_resource *positioner)
{
    auto *d = (xdg_surface_data *)wl_resource_get_user_data(res);
    (void)parent;

    int32_t px = 0, py = 0, pw = 1, ph = 1;
    if (positioner) {
        auto *pd = (xdg_positioner_data *)wl_resource_get_user_data(positioner);
        if (pd && pd->width > 0 && pd->height > 0) {
            pw = pd->width;
            ph = pd->height;
            positioner_compute_geometry(pd, &px, &py);

            // Apply constraint adjustments so the popup stays on-screen.
            // Positions are in parent surface coordinates; we use the output
            // dimensions (matching what output.cpp advertises) as the boundary,
            // which is accurate for a window whose left edge is at x=0.
            int32_t OUT_W, OUT_H;
            output_logical_size(d->state, &OUT_W, &OUT_H);
            uint32_t ca = pd->constraint_adjustment;

            // FLIP_X: if popup falls off the right/left, recompute with X-flipped
            // anchor+gravity and keep the result if it actually fits better.
            if (ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X) {
                if (px + pw > OUT_W || px < 0) {
                    xdg_positioner_data flipped = *pd;
                    flipped.anchor              = flip_x(flipped.anchor);
                    flipped.gravity             = flip_x(flipped.gravity);
                    int32_t fpx, fpy;
                    positioner_compute_geometry(&flipped, &fpx, &fpy);
                    // Prefer the flipped position if it reduces overflow
                    int32_t cur_overflow = std::max(0, px + pw - OUT_W) + std::max(0, -px);
                    int32_t new_overflow = std::max(0, fpx + pw - OUT_W) + std::max(0, -fpx);
                    if (new_overflow < cur_overflow) px = fpx;
                }
            }

            // SLIDE_X: clamp to output bounds after any flip
            if (ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X) {
                if (px + pw > OUT_W) px = OUT_W - pw;
                if (px < 0) px = 0;
            }

            // FLIP_Y: same logic on the vertical axis
            if (ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y) {
                if (py + ph > OUT_H || py < 0) {
                    xdg_positioner_data flipped = *pd;
                    flipped.anchor              = flip_y(flipped.anchor);
                    flipped.gravity             = flip_y(flipped.gravity);
                    int32_t fpx, fpy;
                    positioner_compute_geometry(&flipped, &fpx, &fpy);
                    int32_t cur_overflow = std::max(0, py + ph - OUT_H) + std::max(0, -py);
                    int32_t new_overflow = std::max(0, fpy + ph - OUT_H) + std::max(0, -fpy);
                    if (new_overflow < cur_overflow) py = fpy;
                }
            }

            // SLIDE_Y: clamp
            if (ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y) {
                if (py + ph > OUT_H) py = OUT_H - ph;
                if (py < 0) py = 0;
            }
        }
    }

    // Mark the underlying wl_surface as a popup with position info
    if (d->surface_res) {
        auto *surf_d = surface_data_from_resource(d->surface_res);
        if (surf_d) {
            surf_d->role    = XWM_SURFACE_ROLE_POPUP;
            surf_d->popup_x = px;
            surf_d->popup_y = py;
            if (parent) {
                auto *parent_xdg = (xdg_surface_data *)wl_resource_get_user_data(parent);
                if (parent_xdg && parent_xdg->surface_res) {
                    auto *parent_surf_d  = surface_data_from_resource(parent_xdg->surface_res);
                    surf_d->popup_parent = parent_surf_d ? parent_surf_d->id : 0;
                    // The positioner gives position in parent surface coordinates, but
                    // the viewer renders the parent's snapshot cropped to its window
                    // geometry.  Subtract the parent's wgeom origin so the popup lands
                    // in the correct position relative to the cropped buffer.
                    if (parent_surf_d && parent_surf_d->wgeom_w > 0) {
                        surf_d->popup_x -= parent_surf_d->wgeom_x;
                        surf_d->popup_y -= parent_surf_d->wgeom_y;
                    }
                }
            }
        }
    }

    auto *pd            = (xdg_popup_data *)calloc(1, sizeof(xdg_popup_data));
    auto *popup_res     = wl_resource_create(client, &xdg_popup_interface,
                                             std::min((uint32_t)wl_resource_get_version(res), 6U), id);
    pd->popup_res       = popup_res;
    pd->xdg_surface_res = res;
    pd->state           = d->state;
    wl_resource_set_implementation(popup_res, &popup_implementation, pd, popup_resource_destroy);
    d->popup_res = popup_res;

    xdg_popup_send_configure(popup_res, px, py, pw, ph);
    uint32_t serial = xwm_next_serial(d->state);
    xdg_surface_send_configure(res, serial);
    std::cout << "xdg_popup: created " << pw << "x" << ph << " at " << px << "," << py
              << " serial=" << serial << std::endl;
}

static void xdg_surface_set_window_geometry(wl_client *, wl_resource *res, int32_t x, int32_t y,
                                            int32_t w, int32_t h)
{
    auto *d = (xdg_surface_data *)wl_resource_get_user_data(res);
    if (d && d->surface_res) {
        auto *surf_d = surface_data_from_resource(d->surface_res);
        if (surf_d) {
            surf_d->wgeom_x = x;
            surf_d->wgeom_y = y;
            surf_d->wgeom_w = w;
            surf_d->wgeom_h = h;
        }
    }
    std::cout << "xdg_surface.set_window_geometry " << x << "," << y << " " << w << "x" << h
              << std::endl;
}

static void xdg_surface_ack_configure(wl_client *, wl_resource * /*res*/, uint32_t serial)
{
    std::cout << "xdg_surface.ack_configure serial=" << serial << std::endl;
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
    if (d) d->surface_res = nullptr;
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

static void wm_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void wm_create_positioner(wl_client *client, wl_resource *res, uint32_t id)
{
    auto *d = (xdg_positioner_data *)calloc(1, sizeof(xdg_positioner_data));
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

    xwm_state *state = (xwm_state *)wl_resource_get_user_data(res);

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

    std::cout << "xdg_wm_base: get_xdg_surface" << std::endl;
}

static void wm_pong(wl_client *, wl_resource *, uint32_t serial)
{
    std::cout << "xdg_wm_base: pong serial=" << serial << std::endl;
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
    wl_resource_set_implementation(res, &wm_implementation, state, nullptr);

    std::cout << "xdg_wm_base: bound version=" << v << std::endl;
}

void xdg_shell_global_create(struct xwm_state *state)
{
    wl_global_create(state->display, &xdg_wm_base_interface, 6, state, xdg_wm_base_bind);
}

void xdg_shell_dismiss_popups(struct xwm_state *state, uint32_t clicked_surface_id)
{
    std::cout << "xdg_popup: dismiss_popups called, clicked=" << clicked_surface_id << std::endl;
    int               n_popups = 0;
    xwm_surface_data *surf;
    wl_list_for_each(surf, &state->surfaces, link)
    {
        if (surf->role != XWM_SURFACE_ROLE_POPUP) continue;
        n_popups++;
        uint32_t popup_surface_id = surf->id;
        std::cout << "  popup surface_id=" << popup_surface_id
                  << " xdg_surface_res=" << (void *)surf->xdg_surface_res << std::endl;
        if (!surf->xdg_surface_res) continue;
        auto *xdg_d = (xdg_surface_data *)wl_resource_get_user_data(surf->xdg_surface_res);
        std::cout << "  xdg_d=" << (void *)xdg_d
                  << " popup_res=" << (xdg_d ? (void *)xdg_d->popup_res : nullptr) << std::endl;
        if (!xdg_d || !xdg_d->popup_res) continue;
        if (clicked_surface_id != popup_surface_id) {
            std::cout << "xdg_popup: sending popup_done to surface_id=" << popup_surface_id
                      << std::endl;
            xdg_popup_send_popup_done(xdg_d->popup_res);
        } else {
            std::cout << "xdg_popup: click was ON the popup, not dismissing\n";
        }
    }
    if (n_popups == 0) std::cout << "  (no popup surfaces found)\n";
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
}
