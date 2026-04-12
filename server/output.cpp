#include "output.hpp"
#include "state.hpp"
#include <wayland-server.h>
#include <algorithm>
#include <iostream>

static const struct wl_output_interface output_implementation = {
    .release = [](wl_client *, wl_resource *res) {
        wl_resource_destroy(res);
    },
};

static void output_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct xwm_state *state = (struct xwm_state *)data;

    uint32_t v = std::min(version, 4u);
    auto *res = wl_resource_create(client, &wl_output_interface, v, id);
    wl_resource_set_implementation(res, &output_implementation, nullptr, nullptr);

    wl_output_send_geometry(res,
        0, 0,           // x, y
        527, 296,       // physical width/height mm (27" 1080p approx)
        WL_OUTPUT_SUBPIXEL_UNKNOWN,
        "xwm", "virtual",
        WL_OUTPUT_TRANSFORM_NORMAL);

    wl_output_send_mode(res,
        WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
        1920, 1080, 60000);

    wl_output_send_scale(res, 1);

    if (v >= 4)
        wl_output_send_name(res, "XWM-1");

    wl_output_send_done(res);

    state->output_resource = res;

    std::cout << "output: bound version=" << v << std::endl;
}

void output_global_create(struct xwm_state *state)
{
    state->output_global = wl_global_create(
        state->display, &wl_output_interface, 4, state, output_bind);
}
