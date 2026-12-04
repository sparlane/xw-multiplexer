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

// Called when viewer `viewer_id` delivers data requested via SEL_FETCH.
// Queues the bytes for a non-blocking write into the app's pipe fd captured
// in offer_receive().  Data from a viewer that wasn't asked is ignored.
void data_device_deliver_incoming_fetch(struct xwm_state *state,
                                         uint64_t viewer_id,
                                         const char *mime,
                                         const uint8_t *data, uint32_t nbytes);

// A viewer went away: close the pipes of app receives it was asked to serve,
// so the apps see EOF instead of waiting forever.
void data_device_cancel_fetches_for_viewer(struct xwm_state *state,
                                            uint64_t viewer_id);

// Free pending receives and in-flight writes (server shutdown).
void data_device_destroy(struct xwm_state *state);
