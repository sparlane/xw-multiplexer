#pragma once

#include <stdint.h>

struct xwm_state;
struct wl_resource;

// wp_fractional_scale_manager_v1 (version 1): each surface's
// wp_fractional_scale_v1 gets preferred_scale = the primary viewer's
// fractional scale (state->output.scale120, from VIEWER_OUTPUT), at once
// and whenever it changes.  Apps then draw at that scale and show the
// result with a wp_viewport.
void fractional_scale_global_create(struct xwm_state *state);

// The output's fractional scale changed: tell every wp_fractional_scale_v1.
void fractional_scale_changed(struct xwm_state *state);

// The surface of `fs` (a wp_fractional_scale_v1) is being destroyed: it
// becomes inert.
void fractional_scale_surface_destroyed(struct wl_resource *fs);
