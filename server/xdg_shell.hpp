#pragma once

#include <wayland-server.h>
#include <vector>
#include "../common/wire.hpp"

struct xwm_state;

void xdg_shell_global_create(struct xwm_state *state);
// Remove the ping timer (shutdown).
void xdg_shell_destroy(struct xwm_state *state);
// False while the client hasn't answered xdg_wm_base.ping in time.
bool xdg_shell_client_responsive(struct xwm_state *state, struct wl_client *client);
// The primary viewer's window was configured: configure the toplevel the
// same (states it can't know are left out).
void xdg_shell_handle_surface_configure(struct xwm_state *state, uint32_t surface_id,
                                        uint32_t width, uint32_t height,
                                        const std::vector<uint32_t> &states);
// A viewer's user asked to close a toplevel: pass it on to the app.
void xdg_shell_close(struct xwm_state *state, uint32_t surface_id);
// Send popup_done to the grabbed popup if clicked_surface_id is outside it
// The output changed: send each configured toplevel new bounds (and its last
// configure again).
void xdg_shell_output_changed(struct xwm_state *state);

// A wl_surface with an xdg_surface is being destroyed (before its
// xdg_surface, as on client disconnect): forget it.
void xdg_shell_surface_destroyed(struct wl_resource *xdg_surface_res);

// The primary viewer answered POPUP_PLACE (or reports a change).
void xdg_shell_popup_placed(struct xwm_state *state, const xwm_popup_placed *msg);
// The primary viewer changed: popups the old one placed are taken over.
void xdg_shell_primary_changed(struct xwm_state *state);
// The parent image of popup `child` moved (crop or scale change).
void xdg_shell_popup_parent_moved(struct xwm_state *state, struct xwm_surface_data *child);
// The primary viewer's real compositor dismissed a popup.
void xdg_shell_popup_done(struct xwm_state *state, uint32_t surface_id);

// A detached toplevel needs a fresh configure and acknowledgement.
void xdg_shell_surface_unmapped(struct xwm_surface_data *surf);
bool xdg_shell_buffer_allowed(struct wl_resource *xdg_surface_res);

// surf was just announced to viewers (SURFACE_NEW): pass on window state
// requests the app made before.
void xdg_shell_surface_announced(struct xwm_surface_data *surf);

// For decoration.cpp: an xdg_toplevel's wl_surface data (nullptr once it is
// gone), its zxdg_toplevel_decoration_v1 (one at most), and sending its
// last configure again (after a decoration configure).
struct xwm_surface_data *xdg_shell_toplevel_surface(struct wl_resource *toplevel);
struct wl_resource      *xdg_shell_toplevel_decoration(struct wl_resource *toplevel);
void xdg_shell_toplevel_set_decoration(struct wl_resource *toplevel, struct wl_resource *deco);
void xdg_shell_toplevel_reconfigure(struct wl_resource *toplevel);

void xdg_shell_dismiss_popups(struct xwm_state *state, uint32_t clicked_surface_id);
