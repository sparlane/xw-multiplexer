#pragma once

#include <wayland-server.h>
#include <stdint.h>

struct xwm_session; // defined in session.cpp

struct xwm_state {
    struct wl_display *display;
    uint32_t           next_serial;
    struct wl_list     surfaces;   // xwm_surface_data::link
    struct wl_global  *output_global;
    struct wl_global  *seat_global;
    struct wl_resource *seat_resource;
    struct wl_resource *keyboard_resource;
    struct wl_resource *pointer_resource;
    struct wl_resource *output_resource;
    struct xwm_session *session;    // session manager (viewer socket)
    struct wl_event_source *frame_timer; // 60Hz frame pacing
    struct wl_resource *cursor_surface; // current cursor wl_surface (or nullptr)
    struct wl_listener  cursor_surface_listener; // fires when cursor surface is destroyed
    int32_t             cursor_hotspot_x;
    int32_t             cursor_hotspot_y;
    uint32_t            next_surface_id = 1;  // monotonic counter for surface IDs
};

static inline uint32_t xwm_next_serial(struct xwm_state *state)
{
    return ++state->next_serial;
}
