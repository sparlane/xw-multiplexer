// wp_fractional_scale_v1: see fractional_scale.hpp.
#include "fractional_scale.hpp"
#include "compositor.hpp"
#include "state.hpp"
#include "../fractional-scale-v1-server.h"

// A wp_fractional_scale_v1's user data is its wl_surface resource (nullptr
// once the surface is gone); live ones are linked in
// state->fractional_scales.
static void fs_resource_destroy(wl_resource *res)
{
    wl_list_remove(wl_resource_get_link(res));
    auto *surface = (wl_resource *)wl_resource_get_user_data(res);
    auto *d       = surface ? surface_data_from_resource(surface) : nullptr;
    if (d) d->fractional_scale = nullptr;
}

static const struct wp_fractional_scale_v1_interface fs_impl = {
    .destroy = [](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
};

void fractional_scale_surface_destroyed(wl_resource *fs)
{
    wl_resource_set_user_data(fs, nullptr);
    wl_list_remove(wl_resource_get_link(fs));
    wl_list_init(wl_resource_get_link(fs));
}

static void manager_get_fractional_scale(wl_client *client, wl_resource *res, uint32_t id,
                                         wl_resource *surface)
{
    auto *state = (xwm_state *)wl_resource_get_user_data(res);
    auto *d     = surface_data_from_resource(surface);
    if (!d) return;
    if (d->fractional_scale) {
        wl_resource_post_error(res, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
                               "the surface already has a wp_fractional_scale_v1");
        return;
    }
    wl_resource *fs = wl_resource_create(client, &wp_fractional_scale_v1_interface, 1, id);
    if (!fs) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(fs, &fs_impl, surface, fs_resource_destroy);
    wl_list_insert(&state->fractional_scales, wl_resource_get_link(fs));
    d->fractional_scale = fs;
    wp_fractional_scale_v1_send_preferred_scale(fs, (uint32_t)state->output.scale120);
}

static const struct wp_fractional_scale_manager_v1_interface manager_impl = {
    .destroy              = [](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
    .get_fractional_scale = manager_get_fractional_scale,
};

static void manager_bind(wl_client *client, void *data, uint32_t, uint32_t id)
{
    wl_resource *res = wl_resource_create(client, &wp_fractional_scale_manager_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &manager_impl, data, nullptr);
}

void fractional_scale_global_create(xwm_state *state)
{
    wl_list_init(&state->fractional_scales);
    wl_global_create(state->display, &wp_fractional_scale_manager_v1_interface, 1, state,
                     manager_bind);
}

void fractional_scale_changed(xwm_state *state)
{
    wl_resource *fs;
    wl_resource_for_each(fs, &state->fractional_scales)
        wp_fractional_scale_v1_send_preferred_scale(fs, (uint32_t)state->output.scale120);
}
