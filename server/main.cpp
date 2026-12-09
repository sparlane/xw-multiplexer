#include "state.hpp"
#include "../common/log.hpp"
#include "compositor.hpp"
#include "presentation.hpp"
#include "cursor_shape.hpp"
#include "primary_selection.hpp"
#include "viewporter.hpp"
#include "fractional_scale.hpp"
#include "decoration.hpp"
#include "output.hpp"
#include "seat.hpp"
#include "xdg_shell.hpp"
#include "session.hpp"
#include "data_device.hpp"
#include <signal.h>
#include <wayland-server.h>
#include <cstdio>
#include <iostream>
#include <cstdlib>
#include <cstring>

// ---------------------------------------------------------------------------
// Signal handling — SIGTERM/SIGINT cause a clean exit via wl_display_terminate
// so that destructors and LSan leak-checking run at process exit.
// ---------------------------------------------------------------------------
static struct wl_display *g_display_sig = nullptr;
static void               on_terminate(int)
{
    if (g_display_sig) wl_display_terminate(g_display_sig);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char *argv[])
{
    // Log lines appear as they happen even when stdout is a file or pipe.
    setvbuf(stdout, nullptr, _IOLBF, 0);

    const char *socket_name = nullptr;
    bool        allow_run   = true;
    // Options taking a value consume the following argument; unknown
    // arguments are ignored.
    int i = 1;
    while (i < argc) {
        const char *opt = argv[i++];
        if (strcmp(opt, "--socket") == 0 && i < argc)
            socket_name = argv[i++];
        else if (strcmp(opt, "--no-run") == 0)
            allow_run = false;
    }

    auto *display = wl_display_create();
    if (!display) {
        std::cerr << "Failed to create wl_display\n";
        return 1;
    }

    auto *state      = new xwm_state{};
    state->display   = display;
    state->allow_run = allow_run;

    const char *socket =
        socket_name ? (wl_display_add_socket(display, socket_name) == 0 ? socket_name : nullptr)
                    : wl_display_add_socket_auto(display);
    if (!socket) {
        std::cerr << "Failed to create Wayland socket\n";
        wl_display_destroy(display);
        delete state;
        return 1;
    }
    std::cout << "WAYLAND_DISPLAY=" << socket << std::endl;

    // Core globals
    compositor_global_create(state);
    presentation_global_create(state);
    cursor_shape_global_create(state);
    wl_display_init_shm(display);
    wl_display_add_shm_format(display, WL_SHM_FORMAT_ARGB8888);
    wl_display_add_shm_format(display, WL_SHM_FORMAT_XRGB8888);

    // Output and seat (required by GTK before it will open windows)
    output_global_create(state);
    seat_global_create(state);

    // XDG shell
    xdg_shell_global_create(state);

    // wl_subcompositor support for subsurface-based GTK windows
    subcompositor_global_create(state);

    // Data device manager (clipboard/DnD — GTK requires this to start)
    data_device_global_create(state);
    primary_selection_global_create(state);
    viewporter_global_create(state);
    fractional_scale_global_create(state);
    decoration_global_create(state);

    // Session manager: viewer socket (separate from Wayland socket)
    const char *sess_name = socket_name ? socket_name : socket;
    if (!session_init(state, sess_name)) {
        std::cerr << "xw-server: failed to create viewer socket\n";
        session_destroy(state);
        xdg_shell_destroy(state);
        data_device_destroy(state);
        wl_display_destroy(display);
        delete state;
        return 1;
    }
    compositor_start_frame_timer(state);

    // Ignore SIGPIPE so write() to a closed viewer fd returns EPIPE instead of
    // killing the server.
    signal(SIGPIPE, SIG_IGN);
    // Programs started for viewers (XWM_MSG_RUN) are reaped by the kernel;
    // runner_spawn restores the default for them.
    signal(SIGCHLD, SIG_IGN);
    // Clean shutdown on SIGTERM/SIGINT: wl_display_run() returns, cleanup runs,
    // and LSan can check for leaks at exit.
    g_display_sig = display;
    signal(SIGTERM, on_terminate);
    signal(SIGINT, on_terminate);

    XWM_LOG_INFO << "xw-server running, waiting for clients...\n";
    wl_display_run(display);

    if (state->frame_timer) wl_event_source_remove(state->frame_timer);
    xdg_shell_destroy(state);
    // Disconnect the apps first: their resources' destroy handlers still
    // use the session, and per-client state is freed with them.
    wl_display_destroy_clients(display);
    session_destroy(state);
    data_device_destroy(state);
    wl_display_destroy(display);
    delete state;
    return 0;
}
