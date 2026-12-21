#include "output.hpp"
#include "../common/log.hpp"
#include "state.hpp"
#include "compositor.hpp"
#include "fractional_scale.hpp"
#include <wayland-server.h>
#include <algorithm>
#include <iostream>

static const struct wl_output_interface output_implementation = {
    .release = [](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
};

static void output_resource_destroy(wl_resource *res) { wl_list_remove(wl_resource_get_link(res)); }

// Geometry, mode and scale, followed by done (v2+).
static void send_output_state(wl_resource *res, const xwm_output_info &o, bool initial)
{
    const uint32_t v = (uint32_t)wl_resource_get_version(res);
    wl_output_send_geometry(res, 0, 0, o.phys_width_mm, o.phys_height_mm,
                            WL_OUTPUT_SUBPIXEL_UNKNOWN, o.make.c_str(), o.model.c_str(),
                            WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, o.width, o.height,
                        o.refresh_mhz);
    if (v >= WL_OUTPUT_SCALE_SINCE_VERSION) wl_output_send_scale(res, o.scale);
    // The name may only be sent once, right after binding.
    if (initial && v >= WL_OUTPUT_NAME_SINCE_VERSION) wl_output_send_name(res, "XWM-1");
    if (v >= WL_OUTPUT_DONE_SINCE_VERSION) wl_output_send_done(res);
}

static void output_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct xwm_state *state = (struct xwm_state *)data;

    uint32_t v   = std::min(version, 4u);
    auto    *res = wl_resource_create(client, &wl_output_interface, v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &output_implementation, state, output_resource_destroy);
    wl_list_insert(&state->output_resources, wl_resource_get_link(res));

    send_output_state(res, state->output, true);

    // Surfaces this client already shows are on this output.
    compositor_send_enter_for_output(state, res);

    XWM_LOG_DEBUG << "output: bound version=" << v << std::endl;
}

void output_global_create(struct xwm_state *state)
{
    wl_list_init(&state->output_resources);
    state->output_global =
        wl_global_create(state->display, &wl_output_interface, 4, state, output_bind);
}

bool output_update(struct xwm_state *state, const xwm_output_info &info)
{
    if (info == state->output) return false;
    const bool fractional = info.scale120 != state->output.scale120;
    state->output         = info;
    if (fractional) fractional_scale_changed(state);
    wl_resource *res;
    wl_resource_for_each(res, &state->output_resources) send_output_state(res, info, false);
    XWM_LOG_INFO << "output: now " << info.width << "x" << info.height << " @" << info.refresh_mhz
                 << "mHz scale " << info.scale << " (" << info.scale120 << "/120)" << std::endl;
    return true;
}

void output_set_entered(xwm_state *state, wl_resource *surface_res, bool entered)
{
    wl_client   *client = wl_resource_get_client(surface_res);
    wl_resource *res;
    wl_resource_for_each(res, &state->output_resources)
    {
        if (wl_resource_get_client(res) != client) continue;
        if (entered)
            wl_surface_send_enter(surface_res, res);
        else
            wl_surface_send_leave(surface_res, res);
    }
}
