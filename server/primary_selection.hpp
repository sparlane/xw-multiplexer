#pragma once
#include <string>
#include <vector>

struct xwm_state;
struct wl_client;

// zwp_primary_selection_device_manager_v1: the selection apps set when text
// is selected and paste with the middle button.  It works as the clipboard
// does (data_device.cpp): an app's selection goes to the primary viewer as
// PSEL_OFFER and its data on request (PSEL_REQ → PSEL_DATA); the real
// compositor's selection (PSEL_INCOMING) is offered to the focused app, which
// reads it through the viewer (PSEL_FETCH → PSEL_FETCHED).  Viewers older
// than protocol 14 aren't involved.
void primary_selection_global_create(struct xwm_state *state);

// The real compositor's primary selection changed (empty: cleared): offer
// it to the keyboard-focused client's devices (others get it with focus).
void primary_selection_set_incoming(struct xwm_state *state, const std::vector<std::string> &mimes);

// Keyboard focus is about to move to `client` (before wl_keyboard.enter):
// tell its devices the current primary selection (none: cleared).
void primary_selection_focus_client(struct xwm_state *state, struct wl_client *client);
