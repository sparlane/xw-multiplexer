#pragma once

#include <wayland-server.h>

struct xwm_state;

void seat_global_create(struct xwm_state *state);

// Send keyboard/pointer events to the focused client
void seat_send_key(struct xwm_state *state, uint32_t time_ms, uint32_t key, uint32_t key_state);
void seat_send_modifiers(struct xwm_state *state, uint32_t depressed, uint32_t latched,
                         uint32_t locked, uint32_t group);
void seat_send_pointer_enter(struct xwm_state *state, uint32_t surface_id,
                              wl_fixed_t sx, wl_fixed_t sy);
void seat_send_pointer_leave(struct xwm_state *state, uint32_t surface_id);
void seat_send_pointer_axis(struct xwm_state *state, uint32_t time_ms,
                             uint32_t axis, wl_fixed_t value);
void seat_send_pointer_motion(struct xwm_state *state, uint32_t time_ms,
                               wl_fixed_t sx, wl_fixed_t sy);
void seat_send_pointer_button(struct xwm_state *state, uint32_t time_ms,
                               uint32_t button, uint32_t button_state);
void seat_set_keyboard_focus(struct xwm_state *state, struct wl_resource *surface);
