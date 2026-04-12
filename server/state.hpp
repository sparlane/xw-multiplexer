#pragma once

#include <wayland-server.h>
#include <stdint.h>

struct xwm_state {
    struct wl_display *display;
    uint32_t           next_serial;
    struct wl_list     surfaces;   // xwm_surface_data::link
    struct wl_global  *output_global;
    struct wl_global  *seat_global;
    struct wl_resource *seat_resource;      // first bound seat (per session, one client)
    struct wl_resource *keyboard_resource;
    struct wl_resource *pointer_resource;
    struct wl_resource *output_resource;
};

static inline uint32_t xwm_next_serial(struct xwm_state *state)
{
    return ++state->next_serial;
}
