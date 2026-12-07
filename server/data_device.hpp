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

// Called when viewer `viewer_id` delivers data requested via SEL_FETCH.
// Queues the bytes for a non-blocking write into the app's pipe fd captured
// in offer_receive().  Data from a viewer that wasn't asked is ignored.
void data_device_deliver_incoming_fetch(struct xwm_state *state, uint64_t viewer_id,
                                        xwm_sel_kind kind, const char *mime, const uint8_t *data,
                                        uint32_t nbytes);

// An app called receive() on an offer of the real compositor's selection:
// ask the primary viewer for the data, to be written into fd (the app's
// pipe; closed at once, giving the app EOF, when no viewer can be asked).
void data_device_request_incoming(struct xwm_state *state, xwm_sel_kind kind, const char *mime,
                                  int fd);

// A viewer went away: close the pipes of app receives it was asked to serve,
// so the apps see EOF instead of waiting forever.
void data_device_cancel_fetches_for_viewer(struct xwm_state *state, uint64_t viewer_id);

// Free pending receives and in-flight writes (server shutdown).
void data_device_destroy(struct xwm_state *state);
