#pragma once

#include <wayland-server.h>

struct xwm_state;
struct xwm_output_info;

void output_global_create(struct xwm_state *state);

// Advertise `info` on every bound wl_output.  Returns false if nothing changed.
bool output_update(struct xwm_state *state, const xwm_output_info &info);

// wl_surface.enter or leave for each of the surface's client's wl_output resources.
void output_set_entered(struct xwm_state *state, struct wl_resource *surface_res, bool entered);
