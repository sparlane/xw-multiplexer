#pragma once

#include <stdint.h>
#include "../common/wire.hpp"

struct xwm_state;
struct xwm_surface_data;

// Initialise the viewer socket and integrate it into the wl_event_loop.
// name: short session name used in the socket path (e.g. "0").
bool session_init(struct xwm_state *state, const char *name);

// Optionally also listen on a TCP port for remote viewers.
// host may be nullptr to bind to all interfaces (0.0.0.0).
bool session_listen_tcp(struct xwm_state *state, const char *host, uint16_t port);

// Called from compositor.cpp after every surface commit with a fresh snapshot.
void session_broadcast_frame(struct xwm_state *state,
                             struct xwm_surface_data *surf);

// Called when a surface is destroyed.
void session_surface_removed(struct xwm_state *state, uint32_t surface_id);

// Called when a surface title changes.
void session_surface_set_title(struct xwm_state *state, uint32_t surface_id, const char *title);

// Called when a surface app-id changes.
void session_surface_set_app_id(struct xwm_state *state, uint32_t surface_id, const char *app_id);

// Send cursor image + hotspot to all viewers.
void session_send_cursor(struct xwm_state *state, struct xwm_surface_data *surf,
                         int32_t hotspot_x, int32_t hotspot_y);

// Notify the primary viewer that a surface requested an interactive move.
void session_surface_move_requested(struct xwm_state *state, uint32_t surface_id);

// Notify the primary viewer that a surface requested an interactive resize.
void session_surface_resize_requested(struct xwm_state *state,
                                      uint32_t surface_id,
                                      uint32_t edges);

// Notify the primary viewer that a surface requested maximize.
void session_surface_maximize_requested(struct xwm_state *state, uint32_t surface_id);

// Notify the primary viewer that a surface requested unmaximize.
void session_surface_unmaximize_requested(struct xwm_state *state,
                                           uint32_t surface_id);

// Returns the viewer socket path (for display to the user).
const char *session_socket_path(struct xwm_state *state);

// Tear down the session: remove event sources, close FDs, unlink socket, free memory.
void session_destroy(struct xwm_state *state);
