#pragma once
#include <wayland-server.h>
#include <vector>
#include <string>
#include <stdint.h>
#include "state.hpp"

// Register the wl_data_device_manager global and initialise clipboard state.
void data_device_global_create(struct xwm_state *state);

// Called when the viewer reports the real compositor has set a new selection.
// Announces the offer to the keyboard-focused client's data devices (others
// get it with focus: data_device_focus_client).  Pass an empty vector to
// clear the incoming selection.
void data_device_set_incoming_selection(struct xwm_state               *state,
                                        const std::vector<std::string> &mimes);

// Keyboard focus is about to move to `client` (before wl_keyboard.enter):
// tell its data devices the current selection (none: cleared).
void data_device_focus_client(struct xwm_state *state, struct wl_client *client);

// Deliver a matched reply to the app without blocking the event loop.
void data_device_write(struct xwm_state *state, int fd, const uint8_t *data, uint32_t nbytes);

// Free in-flight writes on shutdown.
void data_device_destroy(struct xwm_state *state);
