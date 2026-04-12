#include "state.hpp"
#include "compositor.hpp"
#include "output.hpp"
#include "seat.hpp"
#include "xdg_shell.hpp"
#include "session.hpp"
#include <wayland-server.h>
#include <iostream>
#include <cstdlib>
#include <cstring>

// ---------------------------------------------------------------------------
// wl_data_device_manager (stub — required by GTK but unused for now)
// ---------------------------------------------------------------------------

static void ddm_bind(wl_client *, void *, uint32_t, uint32_t) {}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char *argv[])
{
    const char *socket_name = nullptr;
    for (int i = 1; i < argc - 1; ++i) {
        if (strcmp(argv[i], "--socket") == 0)
            socket_name = argv[i + 1];
    }

    auto *display = wl_display_create();
    if (!display) {
        std::cerr << "Failed to create wl_display\n";
        return 1;
    }

    auto *state = new xwm_state{};
    state->display = display;

    const char *socket = socket_name
        ? (wl_display_add_socket(display, socket_name) == 0 ? socket_name : nullptr)
        : wl_display_add_socket_auto(display);
    if (!socket) {
        std::cerr << "Failed to create Wayland socket\n";
        wl_display_destroy(display);
        return 1;
    }
    std::cout << "WAYLAND_DISPLAY=" << socket << std::endl;

    // Core globals
    compositor_global_create(state);
    wl_display_init_shm(display);
    wl_display_add_shm_format(display, WL_SHM_FORMAT_ARGB8888);
    wl_display_add_shm_format(display, WL_SHM_FORMAT_XRGB8888);

    // Output and seat (required by GTK before it will open windows)
    output_global_create(state);
    seat_global_create(state);

    // XDG shell
    xdg_shell_global_create(state);

    // Data device manager stub (GTK binds this but we don't need it yet)
    wl_global_create(display, &wl_data_device_manager_interface, 3, state, ddm_bind);

    // Session manager: viewer socket (separate from Wayland socket)
    const char *sess_name = socket_name ? socket_name : socket;
    if (!session_init(state, sess_name)) {
        std::cerr << "xw-server: failed to create viewer socket\n";
        // Non-fatal: continue without viewer support
    }

    std::cout << "xw-server running, waiting for clients...\n";
    wl_display_run(display);

    wl_display_destroy(display);
    delete state;
    return 0;
}
