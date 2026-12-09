#pragma once

#include <stdint.h>

struct xwm_state;
struct wl_resource;

// zxdg_decoration_manager_v1 (version 1): who draws a toplevel's title bar
// and borders.  An app is told server_side when the primary viewer's real
// compositor can draw them (VIEWER_FEATURES with XWM_VIEWER_FEATURE_SSD,
// state->ssd_available) and the app doesn't ask for client_side; else
// client_side.  The mode goes to viewers (SURFACE_DECORATION), which ask
// their real compositor for the same.
void decoration_global_create(struct xwm_state *state);

// state->ssd_available changed (a new primary viewer, or its report): tell
// every app whose mode changes (configure, then xdg_surface.configure).
void decoration_update(struct xwm_state *state);

// The xdg_toplevel of decoration `deco` is being destroyed: it is inert.
void decoration_toplevel_destroyed(struct wl_resource *deco);
