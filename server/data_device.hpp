#pragma once
#include <wayland-server.h>
#include <vector>
#include <string>
#include <stdint.h>

struct xwm_state;

// Register the wl_data_device_manager global and initialise clipboard state.
void data_device_global_create(struct xwm_state *state);

// Called when the viewer reports the real compositor has set a new selection.
// Announces the offer to all connected data devices so apps can paste.
// Pass an empty vector to clear the incoming selection.
void data_device_set_incoming_selection(struct xwm_state *state,
                                         const std::vector<std::string> &mimes);

// Called when the viewer delivers data requested via SEL_FETCH.
// Writes the bytes to the app's pipe fd that was captured in offer_receive().
void data_device_deliver_incoming_fetch(struct xwm_state *state,
                                         const char *mime,
                                         const uint8_t *data, uint32_t nbytes);
