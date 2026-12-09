#pragma once

#include <stdint.h>
#include <vector>
#include "../common/wire.hpp"
#include <pixman.h>
#include "state.hpp" // xwm_sel_kind

struct xwm_state;
struct xwm_surface_data;

// Initialise the viewer socket and integrate it into the wl_event_loop.
// name: short session name used in the socket path (e.g. "0").
bool session_init(struct xwm_state *state, const char *name);

// Whether any viewer is connected.
bool session_has_viewers(const struct xwm_state *state);
// The primary viewer's protocol version, 0 if there is none.
uint32_t session_primary_version(struct xwm_state *state);

// Called from compositor.cpp after every surface commit with a fresh snapshot.
// Tell viewers that `damage` (snapshot coordinates) of surf's snapshot changed.
// Frames are encoded per viewer when they are actually sent, so a slow viewer
// gets one update covering all damage since its last frame.
void session_broadcast_frame(struct xwm_state *state, struct xwm_surface_data *surf,
                             const pixman_region32_t *damage);

// Called when a surface is destroyed.
void session_surface_removed(struct xwm_state *state, uint32_t surface_id);

// Called when a surface title changes.
void session_surface_set_title(struct xwm_state *state, uint32_t surface_id, const char *title);

// Called when a surface app-id changes.
void session_surface_set_app_id(struct xwm_state *state, uint32_t surface_id, const char *app_id);

// Send cursor image + hotspot to all viewers.
void session_send_cursor(struct xwm_state *state, struct xwm_surface_data *surf, int32_t hotspot_x,
                         int32_t hotspot_y);

// Send a named cursor shape (wp_cursor_shape_v1) to the viewers that know
// CURSOR_SHAPE.
void session_send_cursor_shape(struct xwm_state *state, uint32_t shape);

// Notify the primary viewer that a surface requested an interactive move.
void session_surface_move_requested(struct xwm_state *state, uint32_t surface_id);

// Notify the primary viewer that a surface requested an interactive resize.
void session_surface_resize_requested(struct xwm_state *state, uint32_t surface_id, uint32_t edges);

// A popup's position changed, or its parent's image moved under it: send
// its position relative to the parent's image (surface_popup_viewer_pos).
void session_popup_moved(struct xwm_state *state, const struct xwm_surface_data *surf);

// `surf`'s viewport changed: tell viewers (SURFACE_VIEWPORT).
void session_surface_viewport(struct xwm_state *state, const struct xwm_surface_data *surf);

// The app restacked `surf`'s sub-surfaces: tell viewers (SURFACE_STACK).
void session_surface_stack(struct xwm_state *state, const struct xwm_surface_data *surf);

// Send a toplevel's window geometry (surf->viewer_geom) to every viewer.
void session_surface_geometry(struct xwm_state *state, const struct xwm_surface_data *surf);
// Send a toplevel's decoration mode (surf->decoration_mode) to every viewer.
void session_surface_decoration(struct xwm_state *state, const struct xwm_surface_data *surf);
// Send a toplevel's parent (surf->toplevel_parent) to every viewer.
void session_surface_parent(struct xwm_state *state, const struct xwm_surface_data *surf);
// Ask the primary viewer to show a toplevel's window menu at x, y.
void session_surface_window_menu(struct xwm_state *state, uint32_t surface_id, int32_t x,
                                 int32_t y);
// Send a toplevel's size limits (surf->viewer_limits) to every viewer.
void session_surface_size_limits(struct xwm_state *state, const struct xwm_surface_data *surf);

// Send a surface's input region (surf->viewer_input*) to every viewer.
void session_surface_input_region(struct xwm_state *state, const struct xwm_surface_data *surf);

// Ask the primary viewer to place a popup with its real compositor.  Returns
// false if there is no primary viewer.
bool session_popup_place(struct xwm_state *state, const xwm_popup_place &msg,
                         const xwm_popup_place_parent &parent);

// Tell viewers the server places this popup from now on (POPUP_ABANDON).
void session_popup_abandon(struct xwm_state *state, uint32_t surface_id);

// Notify the primary viewer that a surface requested maximize.
void session_surface_maximize_requested(struct xwm_state *state, uint32_t surface_id);

// Notify the primary viewer that a surface requested unmaximize.
void session_surface_unmaximize_requested(struct xwm_state *state, uint32_t surface_id);

// Notify the primary viewer (protocol 21+) that a surface asked for
// fullscreen (or not), or to be minimized.
void session_surface_fullscreen_requested(struct xwm_state *state, uint32_t surface_id, bool on);
void session_surface_minimize_requested(struct xwm_state *state, uint32_t surface_id);

// Tell viewers whether toplevel surface_id's app answers pings.
void session_surface_responsive(struct xwm_state *state, uint32_t surface_id, bool responsive);

// Returns the viewer socket path (for display to the user).
const char *session_socket_path(struct xwm_state *state);

// Tear down the session: remove event sources, close FDs, unlink socket, free memory.
void session_destroy(struct xwm_state *state);

// --- Clipboard (selection) ---

// Send the app's selection MIME list to the primary viewer (SEL_OFFER, or
// PSEL_OFFER if it speaks protocol 14).  payload is the raw
// xwm_sel_offer_hdr + null-terminated MIME strings block.
void session_send_sel_offer(struct xwm_state *state, xwm_sel_kind kind, const uint8_t *payload,
                            uint32_t len);

// Tell the primary viewer the app's selection is gone (SEL_CLEAR / PSEL_CLEAR).
void session_send_sel_clear(struct xwm_state *state, xwm_sel_kind kind);

// Ask the primary viewer to fetch data from the real compositor's selection (XWM_MSG_SEL_FETCH).
// Returns the id of the viewer asked, or 0 if there is no primary viewer.
uint64_t session_send_sel_fetch(struct xwm_state *state, xwm_sel_kind kind, const char *mime);

// --- Drag-and-drop ---

// Send DND_START to the primary viewer.  out is already a fully-formed xwm_dnd_start_hdr payload.
void session_send_dnd_start(struct xwm_state *state, const std::vector<uint8_t> &payload);

// Notify the primary viewer that the drag was cancelled (XWM_MSG_DND_CANCEL).
void session_send_dnd_cancel(struct xwm_state *state);
