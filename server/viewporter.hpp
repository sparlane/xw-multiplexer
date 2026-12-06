#pragma once

struct xwm_state;
struct wl_resource;

// wp_viewporter (version 1): a surface's source crop (wp_viewport.set_source)
// and destination size (set_destination), double-buffered in
// xwm_surface_pending and applied by compositor.cpp (surface_viewport_map),
// which keeps such a surface's whole buffer and tells viewers what to show
// at what logical size (XWM_MSG_SURFACE_VIEWPORT).
void viewporter_global_create(struct xwm_state *state);

// The surface of `viewport` (a wp_viewport resource) is being destroyed: the
// viewport becomes inert (its requests are no_surface errors).
void viewport_surface_destroyed(struct wl_resource *viewport);
