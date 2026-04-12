#pragma once

#include <wayland-server.h>
#include <stdint.h>
#include <vector>

struct xwm_state;

// Called by the 60Hz frame timer to fire pending frame callbacks
void compositor_tick(struct xwm_state *state);

// Pending/current double-buffer state for a wl_surface
struct xwm_surface_pending {
    wl_resource *buffer;        // wl_buffer resource (nullptr = detach)
    bool         has_buffer;
    int32_t      attach_x, attach_y;
    wl_resource *frame_callback; // wl_callback resource
    // damage rects accumulated since last commit
    struct damage_rect { int32_t x, y, w, h; };
    std::vector<damage_rect> damage;
};

struct xwm_surface_data {
    wl_resource           *self;
    xwm_state             *state;
    struct wl_list         link;         // in state->surfaces

    xwm_surface_pending    pending;
    xwm_surface_pending    current;

    bool                   is_cursor = false; // set by wl_pointer.set_cursor; never broadcast
    bool                   is_xdg_surface = false; // set by xdg_wm_base.get_xdg_surface

    // Last committed pixel snapshot (ARGB8888/XRGB8888)
    std::vector<uint8_t>   snapshot;
    int32_t                snapshot_width;
    int32_t                snapshot_height;
    uint32_t               snapshot_format;
};

void compositor_global_create(struct xwm_state *state);

// Returns surface data from a wl_surface resource
xwm_surface_data *surface_data_from_resource(struct wl_resource *surface_res);
