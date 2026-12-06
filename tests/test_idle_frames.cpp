/*
 * test_idle_frames: frame callbacks slow down while no viewer is attached,
 * and go back to 60Hz as soon as one connects.
 *
 * Run against a server with XWM_IDLE_FRAME_INTERVAL_MS=500 and no viewers.
 *
 *  1. No viewer: a chain of frame callbacks is paced at the idle interval.
 *  2. A viewer connects while a callback waits: it fires at once.
 *  3. With the viewer: callbacks come at ~60Hz.
 *  4. The viewer leaves: back to the idle interval.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_idle_frames <viewer-socket-path>
 */
#define TEST_NAME "test_idle_frames"
#include "harness.hpp"

static constexpr long IDLE_MS = 500; // the server's XWM_IDLE_FRAME_INTERVAL_MS

static bool fired = false;
static void frame_done(void *, wl_callback *cb, uint32_t)
{
    fired = true;
    wl_callback_destroy(cb);
}
static const wl_callback_listener frame_listener = {frame_done};

static void request_frame(App *a, Toplevel *t)
{
    fired           = false;
    wl_callback *cb = wl_surface_frame(t->surf);
    wl_callback_add_listener(cb, &frame_listener, nullptr);
    wl_surface_commit(t->surf);
    wl_display_flush(a->dpy);
}

// Wait for the requested callback; its arrival time, or -1.
static long wait_frame(App *a, int timeout_ms)
{
    long deadline = now_ms() + timeout_ms;
    while (!fired) {
        long left = deadline - now_ms();
        if (left <= 0) return -1;
        wl_display_dispatch_pending(a->dpy);
        wl_display_flush(a->dpy);
        pollfd pfd{wl_display_get_fd(a->dpy), POLLIN, 0};
        if (poll(&pfd, 1, (int)std::min(left, 20L)) > 0 && wl_display_dispatch(a->dpy) < 0)
            return -1;
    }
    return now_ms();
}

// Time taken by n callbacks, each requested when the previous one fired.
static long chain(App *a, Toplevel *t, int n)
{
    long start = now_ms();
    for (int i = 0; i < n; ++i) {
        request_frame(a, t);
        if (wait_frame(a, (int)(3 * IDLE_MS)) < 0) return -1;
    }
    return now_ms() - start;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    App a;
    if (!app_open(&a)) {
        fprintf(stderr, TEST_NAME ": can't connect the app\n");
        return 1;
    }
    Toplevel t;
    CHECK(map_toplevel(&a, &t, 32, 32, "idle"), "toplevel");
    chain(&a, &t, 1); // line up with the timer

    // 1. Idle: three callbacks span at least two idle intervals.
    long idle = chain(&a, &t, 3);
    CHECK(idle >= 2 * IDLE_MS - 50, "3 callbacks with no viewer took %ld ms (want >= %ld)", idle,
          2 * IDLE_MS - 50);

    // 2. A viewer attaching wakes a waiting callback.
    request_frame(&a, &t);
    Viewer v;
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");
    long attached = now_ms();
    long when     = wait_frame(&a, (int)(3 * IDLE_MS));
    CHECK(when >= 0 && when - attached < IDLE_MS / 2,
          "callback %ld ms after a viewer attached (want < %ld)", when - attached, IDLE_MS / 2);

    // 3. Watched: 60Hz.
    long busy = chain(&a, &t, 10);
    CHECK(busy >= 0 && busy < 2 * IDLE_MS, "10 callbacks with a viewer took %ld ms (want < %ld)",
          busy, 2 * IDLE_MS);

    // 4. Unwatched again.
    viewer_close(&v);
    wl_display_roundtrip(a.dpy);
    chain(&a, &t, 1); // the server noticed and the timer is idle
    idle = chain(&a, &t, 3);
    CHECK(idle >= 2 * IDLE_MS - 50, "3 callbacks after the viewer left took %ld ms (want >= %ld)",
          idle, 2 * IDLE_MS - 50);

    app_close(&a);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
