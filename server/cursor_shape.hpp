#pragma once

struct xwm_state;

// wp_cursor_shape_manager_v1 (version 1): apps name a cursor shape instead
// of drawing one.  A shape set on a wl_pointer follows wl_pointer.set_cursor's
// rules (pointer focus and the latest enter's serial, else ignored) and
// reaches viewers as XWM_MSG_CURSOR_SHAPE.  No tablet is offered, so a
// device for a tablet tool is inert.
void cursor_shape_global_create(struct xwm_state *state);
