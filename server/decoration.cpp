// zxdg_decoration_manager_v1: see decoration.hpp.
#include "decoration.hpp"
#include "compositor.hpp"
#include "session.hpp"
#include "state.hpp"
#include "xdg_shell.hpp"
#include "../common/log.hpp"
#include "../xdg-decoration-unstable-v1-server.h"
#include <iostream>

// A zxdg_toplevel_decoration_v1, linked in state->decorations.
struct xwm_decoration {
    wl_resource *res      = nullptr;
    wl_resource *toplevel = nullptr; // nullptr once the toplevel is gone
    xwm_state   *state    = nullptr;
    uint32_t     wanted   = 0; // set_mode's mode, 0: unset (the compositor picks)
    uint32_t     sent     = 0; // the last configured mode
    wl_list      link;
};

static uint32_t decoration_mode(const xwm_decoration *d)
{
    if (d->wanted == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE || !d->state->ssd_available)
        return ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    return ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
}

// Send the decoration's mode (and, as the protocol requires, an
// xdg_surface.configure) and tell viewers if it changed.
static void decoration_configure(xwm_decoration *d)
{
    if (!d->toplevel) return;
    const uint32_t mode = decoration_mode(d);
    d->sent             = mode;
    zxdg_toplevel_decoration_v1_send_configure(d->res, mode);
    xdg_shell_toplevel_reconfigure(d->toplevel);
    xwm_surface_data *surf = xdg_shell_toplevel_surface(d->toplevel);
    XWM_LOG_DEBUG << "decoration: " << (surf ? surf->id : 0) << " "
                  << (mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE ? "server" : "client")
                  << " side" << std::endl;
    if (surf && surf->decoration_mode != mode) {
        surf->decoration_mode = mode;
        if (surf->announced) session_surface_decoration(d->state, surf);
    }
}

// The app's surface stops having a decoration object: viewers go back to
// the real compositor's default.  (Its window keeps the mode it was shown
// with until then; the app is expected to redraw.)
static void decoration_forget(xwm_decoration *d)
{
    if (!d->toplevel) return;
    if (xwm_surface_data *surf = xdg_shell_toplevel_surface(d->toplevel)) surf->decoration_mode = 0;
    xdg_shell_toplevel_set_decoration(d->toplevel, nullptr);
    d->toplevel = nullptr;
}

static void deco_resource_destroy(wl_resource *res)
{
    auto *d = (xwm_decoration *)wl_resource_get_user_data(res);
    decoration_forget(d);
    wl_list_remove(&d->link);
    delete d;
}

static void deco_set_mode(wl_client *, wl_resource *res, uint32_t mode)
{
    if (mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE &&
        mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE) {
        wl_resource_post_error(res, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_INVALID_MODE,
                               "invalid decoration mode %u", mode);
        return;
    }
    auto *d   = (xwm_decoration *)wl_resource_get_user_data(res);
    d->wanted = mode;
    decoration_configure(d);
}

static void deco_unset_mode(wl_client *, wl_resource *res)
{
    auto *d   = (xwm_decoration *)wl_resource_get_user_data(res);
    d->wanted = 0;
    decoration_configure(d);
}

static const struct zxdg_toplevel_decoration_v1_interface deco_impl = {
    .destroy    = [](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
    .set_mode   = deco_set_mode,
    .unset_mode = deco_unset_mode,
};

void decoration_toplevel_destroyed(wl_resource *deco)
{
    // Inert: the protocol makes this an error (orphaned), but an app closing
    // its window in the wrong order shouldn't lose its connection.
    decoration_forget((xwm_decoration *)wl_resource_get_user_data(deco));
}

static void manager_get_toplevel_decoration(wl_client *client, wl_resource *res, uint32_t id,
                                            wl_resource *toplevel)
{
    auto *state = (xwm_state *)wl_resource_get_user_data(res);
    if (xdg_shell_toplevel_decoration(toplevel)) {
        wl_resource_post_error(res, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
                               "the toplevel already has a decoration object");
        return;
    }
    wl_resource *deco = wl_resource_create(client, &zxdg_toplevel_decoration_v1_interface,
                                           wl_resource_get_version(res), id);
    if (!deco) {
        wl_client_post_no_memory(client);
        return;
    }
    auto *d     = new xwm_decoration{};
    d->res      = deco;
    d->toplevel = toplevel;
    d->state    = state;
    wl_list_insert(&state->decorations, &d->link);
    wl_resource_set_implementation(deco, &deco_impl, d, deco_resource_destroy);
    xdg_shell_toplevel_set_decoration(toplevel, deco);
    // The app may not attach a buffer before the first configure: send it
    // now, with the mode we prefer (set_mode / unset_mode send another).
    decoration_configure(d);
}

static const struct zxdg_decoration_manager_v1_interface manager_impl = {
    .destroy                 = [](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
    .get_toplevel_decoration = manager_get_toplevel_decoration,
};

static void manager_bind(wl_client *client, void *data, uint32_t, uint32_t id)
{
    wl_resource *res = wl_resource_create(client, &zxdg_decoration_manager_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &manager_impl, data, nullptr);
}

void decoration_global_create(xwm_state *state)
{
    wl_list_init(&state->decorations);
    wl_global_create(state->display, &zxdg_decoration_manager_v1_interface, 1, state, manager_bind);
}

void decoration_update(xwm_state *state)
{
    xwm_decoration *d;
    wl_list_for_each(d, &state->decorations, link)
    {
        if (d->sent && d->toplevel && decoration_mode(d) != d->sent) decoration_configure(d);
    }
}
