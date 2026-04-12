#pragma once

#include <wayland-server.h>
#include "../common/wire.hpp"

struct xwm_state;

void xdg_shell_global_create(struct xwm_state *state);
void xdg_shell_handle_surface_configure(struct xwm_state *state,
                                        const xwm_surface_configure *msg);
