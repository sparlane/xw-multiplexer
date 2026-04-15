#include "state.hpp"
#include "compositor.hpp"
#include "output.hpp"
#include "seat.hpp"
#include "xdg_shell.hpp"
#include "session.hpp"
#include "data_device.hpp"
#include <signal.h>
#include <wayland-server.h>
#include <iostream>
#include <cstdlib>
#include <cstring>

// ---------------------------------------------------------------------------
// Signal handling — SIGTERM/SIGINT cause a clean exit via wl_display_terminate
// so that destructors and LSan leak-checking run at process exit.
// ---------------------------------------------------------------------------
static struct wl_display *g_display_sig = nullptr;
static void on_terminate(int) { if (g_display_sig) wl_display_terminate(g_display_sig); }

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char *argv[])
{
    const char *socket_name  = nullptr;
    const char *tcp_host     = nullptr;
    uint16_t    tcp_port     = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc)
            socket_name = argv[++i];
        else if (strcmp(argv[i], "--listen-tcp") == 0 && i + 1 < argc) {
            // Accept "host:port" or just "port"
            char *arg = argv[++i];
            char *colon = strrchr(arg, ':');
            if (colon) { *colon = '\0'; tcp_host = arg; tcp_port = (uint16_t)atoi(colon + 1); }
            else        { tcp_port = (uint16_t)atoi(arg); }
        }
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

    // wl_subcompositor support for subsurface-based GTK windows
    subcompositor_global_create(state);

    // Data device manager (clipboard/DnD — GTK requires this to start)
    data_device_global_create(state);

    // Session manager: viewer socket (separate from Wayland socket)
    const char *sess_name = socket_name ? socket_name : socket;
    if (!session_init(state, sess_name)) {
        std::cerr << "xw-server: failed to create viewer socket\n";
    }
    if (tcp_port > 0) {
        if (!session_listen_tcp(state, tcp_host, tcp_port))
            std::cerr << "xw-server: failed to open TCP port " << tcp_port << "\n";
    }

    // 60Hz frame pacing timer — fires compositor_tick every ~16ms
    state->frame_timer = wl_event_loop_add_timer(
        wl_display_get_event_loop(display),
        [](void *data) -> int {
            auto *s = (xwm_state *)data;
            compositor_tick(s);
            wl_event_source_timer_update(s->frame_timer, 16);
            return 0;
        }, state);
    wl_event_source_timer_update(state->frame_timer, 16);

    // Ignore SIGPIPE so write() to a closed viewer fd returns EPIPE instead of
    // killing the server.
    signal(SIGPIPE, SIG_IGN);
    // Reap child processes launched via "xw-server -- <app>"
    signal(SIGCHLD, SIG_DFL);
    // Clean shutdown on SIGTERM/SIGINT: wl_display_run() returns, cleanup runs,
    // and LSan can check for leaks at exit.
    g_display_sig = display;
    signal(SIGTERM, on_terminate);
    signal(SIGINT,  on_terminate);

    std::cout << "xw-server running, waiting for clients...\n";
    wl_display_run(display);

    wl_event_source_remove(state->frame_timer);
    session_destroy(state);
    wl_display_destroy(display);
    delete state;
    return 0;
}
