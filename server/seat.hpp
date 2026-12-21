#pragma once
#include <string>

#include <wayland-server.h>

#include "../common/wire.hpp"

struct xwm_state;

void seat_global_create(struct xwm_state *state);

// Keyboard and pointer events go to every wl_keyboard / wl_pointer of the
// focused surface's client.  A key for `surface_id` (0 = current focus) moves
// keyboard focus there first; pointer enter moves pointer focus.
void seat_send_key(struct xwm_state *state, uint32_t surface_id, uint32_t time_ms, uint32_t key,
                   uint32_t key_state);
void seat_send_modifiers(struct xwm_state *state, uint32_t surface_id, uint32_t depressed,
                         uint32_t latched, uint32_t locked, uint32_t group);
void seat_send_pointer_enter(struct xwm_state *state, uint32_t surface_id, wl_fixed_t sx,
                             wl_fixed_t sy);
void seat_send_pointer_leave(struct xwm_state *state, uint32_t surface_id);
// Motion/button/axis name their surface; one other than the pointer focus
// moves focus there first, unless buttons are held (implicit grab: events and
// the release stay with the surface that got the press).
void seat_send_pointer_axis(struct xwm_state *state, uint32_t surface_id, uint32_t time_ms,
                            uint32_t axis, wl_fixed_t value);
void seat_send_pointer_motion(struct xwm_state *state, uint32_t surface_id, uint32_t time_ms,
                              wl_fixed_t sx, wl_fixed_t sy);
// One scroll frame (XWM_PTR_SCROLL): each wl_pointer gets the events its
// version has (axis_discrete instead of axis_value120 before v8), then frame.
void seat_send_pointer_scroll(struct xwm_state *state, uint32_t surface_id, uint32_t time_ms,
                              const xwm_ptr_scroll &scroll);
void seat_send_pointer_button(struct xwm_state *state, uint32_t surface_id, uint32_t time_ms,
                              uint32_t button, uint32_t button_state);

// The primary viewer changed: release keys and buttons held through the old
// one and drop pointer focus.
void seat_release_all(struct xwm_state *state);

// Serial checks for requests that must follow user input.  A client can only
// use serials it was sent, for the right kind of event:
//  - cursor: the latest wl_pointer.enter sent on `pointer`, whose client has
//    pointer focus (wl_pointer.set_cursor);
//  - grab: the press of a button that is still held, sent to `client`
//    (xdg_toplevel.move/resize, wl_data_device.start_drag);
//  - input: a recent key or button press sent to `client` (xdg_popup.grab,
//    wl_data_device.set_selection); enters are not user input.
bool seat_cursor_serial_ok(struct xwm_state *state, struct wl_resource *pointer, uint32_t serial);

// The cursor becomes a named shape (wp_cursor_shape_v1; the caller has
// checked the serial): any cursor surface stops being one.
void seat_set_cursor_shape(struct xwm_state *state, uint32_t shape);
bool seat_grab_serial_ok(struct xwm_state *state, struct wl_client *client, uint32_t serial);
bool seat_input_serial_ok(struct xwm_state *state, struct wl_client *client, uint32_t serial);
// Whether a surface of `client` has keyboard focus.
bool seat_has_keyboard_focus(struct xwm_state *state, struct wl_client *client);
// Move keyboard focus (nullptr = none): leave to the old client's keyboards;
// a client gaining focus gets the current selections, then enter + current
// modifiers on its keyboards.
void seat_set_keyboard_focus(struct xwm_state *state, struct wl_resource *surface);

// Compile an XKB_V1 keymap and return it re-serialised, or "" if it doesn't
// compile.  Only normalised keymaps are given to seat_set_keymap.
std::string seat_normalize_keymap(const char *text);

// Replace the keymap and repeat settings sent to every wl_keyboard (no-op if
// unchanged).  `keymap` must come from seat_normalize_keymap.
void seat_set_keymap(struct xwm_state *state, const std::string &keymap, int32_t repeat_rate,
                     int32_t repeat_delay);

void seat_surface_unmapped(struct xwm_state *state, struct wl_resource *surface, uint32_t id);
