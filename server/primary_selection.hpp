#pragma once
#include <string>
#include <vector>

struct xwm_state;

// zwp_primary_selection_device_manager_v1: the selection apps set when text
// is selected and paste with the middle button.  It works as the clipboard
// does (data_device.cpp): an app's selection goes to the primary viewer as
// PSEL_OFFER and its data on request (PSEL_REQ → PSEL_DATA); the real
// compositor's selection (PSEL_INCOMING) is offered to every app, which
// reads it through the viewer (PSEL_FETCH → PSEL_FETCHED).  Viewers older
// than protocol 14 aren't involved.
void primary_selection_global_create(struct xwm_state *state);

// The real compositor's primary selection changed (empty: cleared): offer
// it to every device.
void primary_selection_set_incoming(struct xwm_state *state, const std::vector<std::string> &mimes);
