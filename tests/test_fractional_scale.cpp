/*
 * test_fractional_scale: wp_fractional_scale_v1 follows the primary
 * viewer's fractional scale.
 *
 *  1. A new wp_fractional_scale_v1 gets preferred_scale at once.
 *  2. The primary viewer's VIEWER_OUTPUT with a fractional scale (180 =
 *     1.5) sends it to every wp_fractional_scale_v1, and toplevels get
 *     configure_bounds of the output at that scale (1920x1080 → 1280x720).
 *  3. Another viewer's report changes nothing.
 *  4. A VIEWER_OUTPUT without the fractional part (an older viewer) means
 *     scale * 120; an out-of-range one is ignored the same way.
 *  5. A wp_fractional_scale_v1 whose surface was destroyed is inert.
 *  6. A second one for a surface is fractional_scale_exists.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_fractional_scale <viewer-socket-path>
 */
#define TEST_NAME "test_fractional_scale"
#include "harness.hpp"
#include "../fractional-scale-v1-client.h"

static wp_fractional_scale_manager_v1 *mgr = nullptr;
static void reg_global(void *, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    if (!strcmp(iface, wp_fractional_scale_manager_v1_interface.name))
        mgr = (wp_fractional_scale_manager_v1 *)wl_registry_bind(
            r, name, &wp_fractional_scale_manager_v1_interface, 1);
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static bool bind_mgr(App *a)
{
    mgr              = nullptr;
    wl_registry *reg = wl_display_get_registry(a->dpy);
    wl_registry_add_listener(reg, &reg_listener, nullptr);
    wl_display_roundtrip(a->dpy);
    return mgr != nullptr;
}

struct Scale {
    uint32_t value  = 0;
    int      events = 0;
};
static void preferred(void *data, wp_fractional_scale_v1 *, uint32_t s)
{
    ((Scale *)data)->value = s;
    ((Scale *)data)->events++;
}
static const wp_fractional_scale_v1_listener fs_listener = {preferred};

static int32_t bounds_w = 0, bounds_h = 0;
static void    tl_configure(void *, xdg_toplevel *, int32_t, int32_t, wl_array *) {}
static void    tl_close(void *, xdg_toplevel *) {}
static void    tl_bounds(void *, xdg_toplevel *, int32_t w, int32_t h)
{
    bounds_w = w;
    bounds_h = h;
}
static void                        tl_caps(void *, xdg_toplevel *, wl_array *) {}
static const xdg_toplevel_listener tl_listener = {tl_configure, tl_close, tl_bounds, tl_caps};

// VIEWER_OUTPUT 1920x1080 at `scale`, with the fractional part if scale120.
static void report(Viewer *v, int32_t scale, uint32_t scale120)
{
    xwm_viewer_output o{};
    o.width       = 1920;
    o.height      = 1080;
    o.refresh_mhz = 60000;
    o.scale       = scale;
    uint8_t buf[sizeof(o) + sizeof(xwm_viewer_output_fractional)];
    memcpy(buf, &o, sizeof(o));
    xwm_viewer_output_fractional f{scale120};
    memcpy(buf + sizeof(o), &f, sizeof(f));
    viewer_send(v, XWM_MSG_VIEWER_OUTPUT, buf, scale120 ? sizeof(buf) : sizeof(o));
}

// Dispatch the app until `s` has had more than `events` events (or ms pass).
static bool wait_scale(Viewer *v, App *a, const Scale &s, int events, int ms)
{
    return viewer_wait(
               v, a, [&](const Msg &) { return s.events > events; }, ms) ||
           s.events > events;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    Viewer v; // primary
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");
    Viewer other;
    CHECK(viewer_connect(&other, argv[1]), "second viewer connect");

    App a;
    a.wm_version = 4; // configure_bounds
    if (!app_open(&a) || !bind_mgr(&a)) {
        fprintf(stderr,
                TEST_NAME ": FAIL: can't connect the app, or no fractional scale manager\n");
        return 1;
    }
    report(&v, 1, 120); // a known start
    Toplevel t;
    CHECK(map_toplevel(&a, &t, 32, 32, "fractional"), "toplevel");
    xdg_toplevel_add_listener(t.tl, &tl_listener, nullptr);

    // 1. At once
    Scale                   s;
    wp_fractional_scale_v1 *fs = wp_fractional_scale_manager_v1_get_fractional_scale(mgr, t.surf);
    wp_fractional_scale_v1_add_listener(fs, &fs_listener, &s);
    wl_display_roundtrip(a.dpy);
    CHECK(s.events == 1 && s.value == 120, "first preferred_scale %u (%d events; want 120)",
          s.value, s.events);

    // 2. The primary viewer at 1.5 (its real outputs at scale 2)
    report(&v, 2, 180);
    CHECK(wait_scale(&v, &a, s, 1, 2000) && s.value == 180, "preferred_scale %u (want 180)",
          s.value);
    viewer_wait(&v, &a, [](const Msg &) { return bounds_w == 1280; }, 2000);
    CHECK(bounds_w == 1280 && bounds_h == 720, "configure_bounds %dx%d (want 1280x720)", bounds_w,
          bounds_h);

    // 3. Not the primary viewer
    int n = s.events;
    report(&other, 1, 240);
    CHECK(!wait_scale(&v, &a, s, n, 300), "another viewer's scale reached the app (%u)", s.value);

    // 4. No fractional part: scale * 120; out of range: likewise
    report(&v, 2, 0);
    CHECK(wait_scale(&v, &a, s, n, 2000) && s.value == 240, "preferred_scale %u (want 240)",
          s.value);
    n = s.events;
    report(&v, 1, 60);
    CHECK(wait_scale(&v, &a, s, n, 2000) && s.value == 120, "out of range: %u (want 120)", s.value);

    // 5. Inert once its surface is gone
    wl_surface             *s2 = wl_compositor_create_surface(a.comp);
    Scale                   gone;
    wp_fractional_scale_v1 *fs2 = wp_fractional_scale_manager_v1_get_fractional_scale(mgr, s2);
    wp_fractional_scale_v1_add_listener(fs2, &fs_listener, &gone);
    wl_display_roundtrip(a.dpy);
    wl_surface_destroy(s2);
    wl_display_roundtrip(a.dpy);
    n = gone.events;
    report(&v, 2, 300);
    wait_scale(&v, &a, s, s.events, 2000);
    CHECK(s.value == 300 && gone.events == n, "after its surface went: %d events (main %u)",
          gone.events - n, s.value);
    wp_fractional_scale_v1_destroy(fs2);
    CHECK(wl_display_roundtrip(a.dpy) >= 0, "the app was disconnected");
    report(&v, 1, 120); // back to the default for later tests
    wl_display_roundtrip(a.dpy);
    app_close(&a);

    // 6. Only one per surface
    {
        App e;
        CHECK(app_open(&e) && bind_mgr(&e), "connect");
        wl_surface *s3 = wl_compositor_create_surface(e.comp);
        wp_fractional_scale_manager_v1_get_fractional_scale(mgr, s3);
        wp_fractional_scale_manager_v1_get_fractional_scale(mgr, s3);
        CHECK(app_protocol_error(&e, &wp_fractional_scale_manager_v1_interface,
                                 WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS),
              "a second wp_fractional_scale_v1: expected fractional_scale_exists");
        app_close(&e);
    }

    viewer_close(&other);
    viewer_close(&v);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
