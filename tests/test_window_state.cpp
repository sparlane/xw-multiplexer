/*
 * test_window_state: window state requests (xdg_toplevel.set_maximized and
 * friends) go to the primary viewer's real window, and the app is
 * configured from what the real compositor answers, never with a guess.
 *
 *  1. With a primary viewer, set_maximized sends it SURFACE_MAXIMIZE and the
 *     app no configure; the viewer's SURFACE_CONFIGURE (maximized,
 *     activated) reaches the app as it is.  unset_maximized likewise
 *     (SURFACE_UNMAXIMIZE, no configure).
 *  2. A toplevel asking to be maximized before its first buffer: the
 *     primary viewer gets SURFACE_MAXIMIZE after its SURFACE_NEW, and
 *     nothing for the unset_maximized/unset_fullscreen before it (GTK
 *     sends them for every new window).
 *  3. With no viewer, the server configures the app itself: maximized at
 *     the output's size, keeping its other states; unmaximized at 0x0
 *     (the app picks its size).
 *  4. An xdg_toplevel of version 5 or later gets wm_capabilities, before
 *     its first configure: maximize, fullscreen and minimize (what works
 *     through the viewer).
 *  5. set_fullscreen/unset_fullscreen go to a primary viewer at 21 as
 *     SURFACE_FULLSCREEN (asked before the first buffer: after its
 *     SURFACE_NEW), with no configure until the viewer's; set_minimized
 *     as SURFACE_MINIMIZE.  With no viewer, fullscreen is configured at
 *     the output's size.
 *  6. A primary viewer at 20 can't make its window fullscreen: the app is
 *     configured as it was (not fullscreen), and gets no SURFACE_MINIMIZE
 *     sent anywhere.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_window_state <viewer-socket-path>
 */
#define TEST_NAME "test_window_state"
#include "harness.hpp"

// What the app's xdg_toplevel was last configured with.
struct TlState {
    bool                  caps_before_configure = false;
    std::vector<uint32_t> caps;
    int                   configures = 0;
    int32_t               w = -1, h = -1;
    std::vector<uint32_t> states;
};
static void tl_configure(void *data, xdg_toplevel *, int32_t w, int32_t h, wl_array *states)
{
    auto *s = (TlState *)data;
    s->configures++;
    s->w = w;
    s->h = h;
    s->states.clear();
    const auto *p = (const uint32_t *)states->data;
    for (size_t i = 0; i < states->size / sizeof(uint32_t); ++i) s->states.push_back(p[i]);
}
static void tl_close(void *, xdg_toplevel *) {}
static void tl_bounds(void *, xdg_toplevel *, int32_t, int32_t) {}
static void tl_caps(void *data, xdg_toplevel *, wl_array *caps)
{
    auto *s                  = (TlState *)data;
    s->caps_before_configure = s->configures == 0;
    s->caps.clear();
    const auto *p = (const uint32_t *)caps->data;
    for (size_t i = 0; i < caps->size / sizeof(uint32_t); ++i) s->caps.push_back(p[i]);
}
static const xdg_toplevel_listener tl_listener = {tl_configure, tl_close, tl_bounds, tl_caps};

static bool has(const TlState &s, uint32_t st)
{
    return std::find(s.states.begin(), s.states.end(), st) != s.states.end();
}

// Create a toplevel (configured, no buffer yet).
static bool make_toplevel(App *a, Toplevel *t, TlState *s)
{
    t->surf = wl_compositor_create_surface(a->comp);
    t->xs   = xdg_wm_base_get_xdg_surface(a->wm, t->surf);
    t->tl   = xdg_surface_get_toplevel(t->xs);
    xdg_surface_add_listener(t->xs, &harness_xs_listener, t);
    xdg_toplevel_add_listener(t->tl, &tl_listener, s);
    wl_surface_commit(t->surf);
    wl_display_roundtrip(a->dpy);
    return t->configured_serial != 0;
}

static void draw(App *a, Toplevel *t, int w, int h)
{
    wl_surface_attach(t->surf, make_buffer(a, w, h, 0xff336699), 0, 0);
    wl_surface_damage(t->surf, 0, 0, w, h);
    wl_surface_commit(t->surf);
    wl_display_flush(a->dpy);
}

// Run the app (and drain v, if any) for ms milliseconds.
static void pump(App *a, Viewer *v, int ms)
{
    const long end = now_ms() + ms;
    while (now_ms() < end) {
        if (v) {
            Msg m;
            viewer_next(v, a, &m, 20);
        } else {
            wl_display_roundtrip(a->dpy);
            usleep(10000);
        }
    }
}

// Wait for v to get a message of `type` for surface `id` (the payload starts
// with the surface id).
static bool wait_for(Viewer *v, App *a, uint32_t type, uint32_t id, int ms = 2000)
{
    return viewer_wait(
        v, a,
        [&](const Msg &m) {
            return m.type == type && m.data.size() >= 4 && payload<uint32_t>(m) == id;
        },
        ms);
}

static uint32_t wait_new(Viewer *v, App *a)
{
    Msg m;
    if (!viewer_wait(
            v, a,
            [](const Msg &x) {
                return x.type == XWM_MSG_SURFACE_NEW &&
                       payload<xwm_surface_new>(x).role == XWM_SURFACE_ROLE_TOPLEVEL;
            },
            2000, &m))
        return 0;
    return payload<xwm_surface_new>(m).surface_id;
}

static void viewer_configure(Viewer *v, uint32_t id, uint32_t w, uint32_t h,
                             std::initializer_list<uint32_t> states)
{
    xwm_surface_configure c{};
    c.surface_id = id;
    c.width      = w;
    c.height     = h;
    for (uint32_t s : states) c.state |= xwm_configure_state_bit(s);
    viewer_send(v, XWM_MSG_SURFACE_CONFIGURE, &c, sizeof(c));
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    App a;
    a.wm_version = 6;
    if (!app_open(&a)) {
        fprintf(stderr, TEST_NAME ": FAIL: can't connect the app\n");
        return 1;
    }

    // 3. No viewer: the server configures the app itself
    {
        Toplevel t;
        TlState  s;
        CHECK(make_toplevel(&a, &t, &s), "3: toplevel");
        const std::vector<uint32_t> caps = {XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE,
                                            XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN,
                                            XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE};
        CHECK(s.caps_before_configure && s.caps == caps,
              "4: wm_capabilities (%zu, before configure %d), want maximize, fullscreen, minimize",
              s.caps.size(), s.caps_before_configure);
        draw(&a, &t, 64, 48);
        pump(&a, nullptr, 50);
        const int n = s.configures;
        xdg_toplevel_set_maximized(t.tl);
        pump(&a, nullptr, 100);
        CHECK(s.configures == n + 1 && has(s, XDG_TOPLEVEL_STATE_MAXIMIZED) && s.w > 0 && s.h > 0,
              "3: no viewer: maximize configured %d time(s), %dx%d, maximized %d", s.configures - n,
              s.w, s.h, has(s, XDG_TOPLEVEL_STATE_MAXIMIZED));
        xdg_toplevel_unset_maximized(t.tl);
        pump(&a, nullptr, 100);
        CHECK(s.configures == n + 2 && !has(s, XDG_TOPLEVEL_STATE_MAXIMIZED) && s.w == 0 &&
                  s.h == 0,
              "3: no viewer: unmaximize configured %d time(s), %dx%d, maximized %d",
              s.configures - n - 1, s.w, s.h, has(s, XDG_TOPLEVEL_STATE_MAXIMIZED));
        xdg_toplevel_set_fullscreen(t.tl, nullptr);
        pump(&a, nullptr, 100);
        CHECK(s.configures == n + 3 && has(s, XDG_TOPLEVEL_STATE_FULLSCREEN) && s.w > 0 && s.h > 0,
              "5: no viewer: fullscreen configured %d time(s), %dx%d", s.configures - n - 2, s.w,
              s.h);
        xdg_toplevel_unset_fullscreen(t.tl);
        pump(&a, nullptr, 100);
        CHECK(s.configures == n + 4 && !has(s, XDG_TOPLEVEL_STATE_FULLSCREEN) && s.w == 0,
              "5: no viewer: unfullscreen configured %d time(s), %dx%d", s.configures - n - 3, s.w,
              s.h);
        xdg_toplevel_set_minimized(t.tl); // nothing to do it: ignored
        xdg_toplevel_destroy(t.tl);
        xdg_surface_destroy(t.xs);
        wl_surface_destroy(t.surf);
        wl_display_roundtrip(a.dpy);
    }

    Viewer v;
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");

    // 1. Maximize through the primary viewer
    Toplevel t;
    TlState  s;
    CHECK(make_toplevel(&a, &t, &s), "1: toplevel");
    draw(&a, &t, 64, 48);
    const uint32_t id = wait_new(&v, &a);
    CHECK(id != 0, "1: no SURFACE_NEW");
    pump(&a, &v, 50);
    int n = s.configures;
    xdg_toplevel_set_maximized(t.tl);
    wl_display_flush(a.dpy);
    CHECK(wait_for(&v, &a, XWM_MSG_SURFACE_MAXIMIZE, id), "1: no SURFACE_MAXIMIZE");
    pump(&a, &v, 100);
    CHECK(s.configures == n,
          "1: the app was configured (%dx%d) before the real compositor answered", s.w, s.h);
    viewer_configure(&v, id, 800, 600,
                     {XDG_TOPLEVEL_STATE_MAXIMIZED, XDG_TOPLEVEL_STATE_ACTIVATED});
    pump(&a, &v, 100);
    CHECK(s.configures == n + 1 && s.w == 800 && s.h == 600 &&
              has(s, XDG_TOPLEVEL_STATE_MAXIMIZED) && has(s, XDG_TOPLEVEL_STATE_ACTIVATED),
          "1: real configure: %d, %dx%d", s.configures - n, s.w, s.h);
    n = s.configures;
    xdg_toplevel_unset_maximized(t.tl);
    wl_display_flush(a.dpy);
    CHECK(wait_for(&v, &a, XWM_MSG_SURFACE_UNMAXIMIZE, id), "1: no SURFACE_UNMAXIMIZE");
    pump(&a, &v, 100);
    CHECK(s.configures == n, "1: unmaximize configured the app (%dx%d)", s.w, s.h);

    // 2. Maximized before the first buffer
    {
        Toplevel t2;
        TlState  s2;
        CHECK(make_toplevel(&a, &t2, &s2), "2: toplevel");
        const int n2 = s2.configures;
        xdg_toplevel_unset_fullscreen(t2.tl);
        xdg_toplevel_unset_maximized(t2.tl);
        xdg_toplevel_set_maximized(t2.tl);
        pump(&a, &v, 100);
        CHECK(s2.configures == n2, "2: configured before the viewer had the window");
        draw(&a, &t2, 32, 32);
        const uint32_t id2 = wait_new(&v, &a);
        CHECK(id2 != 0, "2: no SURFACE_NEW");
        bool unset = false;
        CHECK(viewer_wait(
                  &v, &a,
                  [&](const Msg &m) {
                      unset |= m.type == XWM_MSG_SURFACE_UNMAXIMIZE ||
                               m.type == XWM_MSG_SURFACE_FULLSCREEN;
                      return m.type == XWM_MSG_SURFACE_MAXIMIZE &&
                             payload<xwm_surface_maximize>(m).surface_id == id2;
                  },
                  2000),
              "2: no SURFACE_MAXIMIZE after SURFACE_NEW");
        CHECK(!unset, "2: the unsets before the first buffer were sent");
        xdg_toplevel_destroy(t2.tl);
        xdg_surface_destroy(t2.xs);
        wl_surface_destroy(t2.surf);
    }

    // 5. Fullscreen and minimize through a primary viewer at 21
    n = s.configures;
    xdg_toplevel_set_fullscreen(t.tl, nullptr);
    wl_display_flush(a.dpy);
    {
        Msg m;
        CHECK(viewer_wait(
                  &v, &a,
                  [&](const Msg &x) {
                      return x.type == XWM_MSG_SURFACE_FULLSCREEN &&
                             payload<xwm_surface_fullscreen>(x).surface_id == id;
                  },
                  2000, &m) &&
                  payload<xwm_surface_fullscreen>(m).fullscreen == 1,
              "5: no SURFACE_FULLSCREEN(1)");
    }
    pump(&a, &v, 100);
    CHECK(s.configures == n, "5: fullscreen configured the app before the viewer (%dx%d)", s.w,
          s.h);
    viewer_configure(&v, id, 1024, 768,
                     {XDG_TOPLEVEL_STATE_FULLSCREEN, XDG_TOPLEVEL_STATE_ACTIVATED});
    pump(&a, &v, 100);
    CHECK(s.configures == n + 1 && s.w == 1024 && s.h == 768 &&
              has(s, XDG_TOPLEVEL_STATE_FULLSCREEN),
          "5: real fullscreen configure: %d, %dx%d", s.configures - n, s.w, s.h);
    n = s.configures;
    xdg_toplevel_unset_fullscreen(t.tl);
    wl_display_flush(a.dpy);
    {
        Msg m;
        CHECK(viewer_wait(
                  &v, &a,
                  [&](const Msg &x) {
                      return x.type == XWM_MSG_SURFACE_FULLSCREEN &&
                             payload<xwm_surface_fullscreen>(x).surface_id == id;
                  },
                  2000, &m) &&
                  payload<xwm_surface_fullscreen>(m).fullscreen == 0,
              "5: no SURFACE_FULLSCREEN(0)");
    }
    pump(&a, &v, 100);
    CHECK(s.configures == n, "5: unfullscreen configured the app");
    viewer_configure(&v, id, 1024, 768, {XDG_TOPLEVEL_STATE_ACTIVATED}); // the real answer
    xdg_toplevel_set_minimized(t.tl);
    wl_display_flush(a.dpy);
    CHECK(wait_for(&v, &a, XWM_MSG_SURFACE_MINIMIZE, id), "5: no SURFACE_MINIMIZE");
    {
        Toplevel t2;
        TlState  s2;
        CHECK(make_toplevel(&a, &t2, &s2), "5: toplevel");
        xdg_toplevel_set_fullscreen(t2.tl, nullptr);
        pump(&a, &v, 50);
        draw(&a, &t2, 32, 32);
        const uint32_t id2 = wait_new(&v, &a);
        CHECK(id2 != 0 && wait_for(&v, &a, XWM_MSG_SURFACE_FULLSCREEN, id2),
              "5: no SURFACE_FULLSCREEN after SURFACE_NEW");
        xdg_toplevel_destroy(t2.tl);
        xdg_surface_destroy(t2.xs);
        wl_surface_destroy(t2.surf);
    }
    viewer_close(&v);

    // 6. A primary viewer at 20: fullscreen isn't granted, minimize ignored
    Viewer old;
    CHECK(viewer_connect(&old, argv[1], 20), "6: viewer at 20 connect");
    CHECK(wait_for(&old, &a, XWM_MSG_FRAME, id), "6: no FRAME for the window");
    pump(&a, &old, 50);
    n = s.configures;
    xdg_toplevel_set_fullscreen(t.tl, nullptr);
    xdg_toplevel_set_minimized(t.tl);
    wl_display_flush(a.dpy);
    bool got = false;
    viewer_wait(
        &old, &a,
        [&](const Msg &x) {
            got |= x.type == XWM_MSG_SURFACE_FULLSCREEN || x.type == XWM_MSG_SURFACE_MINIMIZE;
            return false;
        },
        200);
    CHECK(!got, "6: a viewer at 20 got SURFACE_FULLSCREEN or SURFACE_MINIMIZE");
    CHECK(s.configures == n + 1 && !has(s, XDG_TOPLEVEL_STATE_FULLSCREEN) && s.w == 1024 &&
              s.h == 768,
          "6: fullscreen with a viewer at 20: %d configure(s), %dx%d, fullscreen %d",
          s.configures - n, s.w, s.h, has(s, XDG_TOPLEVEL_STATE_FULLSCREEN));
    viewer_close(&old);
    app_close(&a);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
