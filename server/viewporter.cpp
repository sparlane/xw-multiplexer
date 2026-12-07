// wp_viewporter: see viewporter.hpp.
#include "viewporter.hpp"
#include "compositor.hpp"
#include "state.hpp"
#include "../common/log.hpp"
#include "../viewporter-server.h"

// A wp_viewport's user data is its wl_surface resource, nullptr once the
// surface is gone.
static xwm_surface_data *viewport_surface(wl_resource *res)
{
    auto *surface = (wl_resource *)wl_resource_get_user_data(res);
    if (!surface) {
        wl_resource_post_error(res, WP_VIEWPORT_ERROR_NO_SURFACE, "the wl_surface was destroyed");
        return nullptr;
    }
    return surface_data_from_resource(surface);
}

static void viewport_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void viewport_set_source(wl_client *, wl_resource *res, wl_fixed_t x, wl_fixed_t y,
                                wl_fixed_t w, wl_fixed_t h)
{
    auto *d = viewport_surface(res);
    if (!d) return;
    const wl_fixed_t unset = wl_fixed_from_int(-1);
    if (x == unset && y == unset && w == unset && h == unset) {
        d->pending.vp_src_w = d->pending.vp_src_h = -1;
        return;
    }
    if (x < 0 || y < 0 || w <= 0 || h <= 0) {
        wl_resource_post_error(res, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid source rectangle");
        return;
    }
    d->pending.vp_src_x = x;
    d->pending.vp_src_y = y;
    d->pending.vp_src_w = w;
    d->pending.vp_src_h = h;
}

static void viewport_set_destination(wl_client *, wl_resource *res, int32_t w, int32_t h)
{
    auto *d = viewport_surface(res);
    if (!d) return;
    if (w == -1 && h == -1) {
        d->pending.vp_dst_w = d->pending.vp_dst_h = -1;
        return;
    }
    if (w <= 0 || h <= 0) {
        wl_resource_post_error(res, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid destination size");
        return;
    }
    d->pending.vp_dst_w = w;
    d->pending.vp_dst_h = h;
}

static const struct wp_viewport_interface viewport_impl = {
    .destroy         = viewport_destroy,
    .set_source      = viewport_set_source,
    .set_destination = viewport_set_destination,
};

// Destroying the viewport removes its state on the surface's next commit.
static void viewport_resource_destroy(wl_resource *res)
{
    auto *surface = (wl_resource *)wl_resource_get_user_data(res);
    auto *d       = surface ? surface_data_from_resource(surface) : nullptr;
    if (!d) return;
    d->viewport         = nullptr;
    d->pending.vp_src_w = d->pending.vp_src_h = -1;
    d->pending.vp_dst_w = d->pending.vp_dst_h = -1;
}

void viewport_surface_destroyed(wl_resource *viewport)
{
    wl_resource_set_user_data(viewport, nullptr);
}

static void viewporter_get_viewport(wl_client *client, wl_resource *res, uint32_t id,
                                    wl_resource *surface)
{
    auto *d = surface_data_from_resource(surface);
    if (!d) return;
    if (d->viewport) {
        wl_resource_post_error(res, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                               "the surface already has a viewport");
        return;
    }
    wl_resource *vp = wl_resource_create(client, &wp_viewport_interface, 1, id);
    if (!vp) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(vp, &viewport_impl, surface, viewport_resource_destroy);
    d->viewport = vp;
}

static const struct wp_viewporter_interface viewporter_impl = {
    .destroy      = [](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
    .get_viewport = viewporter_get_viewport,
};

static void viewporter_bind(wl_client *client, void *data, uint32_t, uint32_t id)
{
    wl_resource *res = wl_resource_create(client, &wp_viewporter_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &viewporter_impl, data, nullptr);
}

void viewporter_global_create(xwm_state *state)
{
    wl_global_create(state->display, &wp_viewporter_interface, 1, state, viewporter_bind);
}
