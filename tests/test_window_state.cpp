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
 *     its first configure: maximize, fullscreen, minimize and the window
 *     menu (what works through the viewer).
 *  5. set_fullscreen/unset_fullscreen go to a primary viewer at 21 as
 *     SURFACE_FULLSCREEN (asked before the first buffer: after its
 *     SURFACE_NEW), with no configure until the viewer's; set_minimized
 *     as SURFACE_MINIMIZE.  With no viewer, fullscreen is configured at
 *     the output's size.
 *  6. A primary viewer at 20 can't make its window fullscreen: the app is
 *     configured as it was (not fullscreen), and gets no SURFACE_MINIMIZE
 *     sent anywhere.
 *  7. set_parent: a dialog whose parent was set before its first buffer
 *     gets SURFACE_PARENT after its SURFACE_NEW; a change, and none, are
 *     sent; a late viewer gets it, a viewer at 23 doesn't; when the parent
 *     goes, its children get its parent (SURFACE_PARENT); a parent that is
 *     the toplevel or its descendant is invalid_parent.
 *  8. show_window_menu with a press serial sends the primary viewer
 *     SURFACE_WINDOW_MENU (x, y as given); with another serial, nothing.
 *  9. SURFACE_CLOSE from a viewer, the primary or not, is one
 *     xdg_toplevel.close for that toplevel's app; the window stays until the
 *     app destroys it.  One for an unknown surface, cut short, or from a viewer
 *     at 27 does nothing.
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
    int                   closes     = 0;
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
static void tl_close(void *data, xdg_toplevel *) { ((TlState *)data)->closes++; }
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

// The latest button press serial the app got
static uint32_t press_serial = 0;
static void     p_enter(void *, wl_pointer *, uint32_t, wl_surface *, wl_fixed_t, wl_fixed_t) {}
static void     p_leave(void *, wl_pointer *, uint32_t, wl_surface *) {}
static void     p_motion(void *, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t) {}
static void     p_button(void *, wl_pointer *, uint32_t serial, uint32_t, uint32_t, uint32_t st)
{
    if (st == WL_POINTER_BUTTON_STATE_PRESSED) press_serial = serial;
}
static void                      p_axis(void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {}
static void                      p_frame(void *, wl_pointer *) {}
static void                      p_axis_source(void *, wl_pointer *, uint32_t) {}
static void                      p_axis_stop(void *, wl_pointer *, uint32_t, uint32_t) {}
static void                      p_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) {}
static void                      p_axis_value120(void *, wl_pointer *, uint32_t, int32_t) {}
static const wl_pointer_listener p_listener = {
    p_enter, p_leave,       p_motion,    p_button,        p_axis,
    p_frame, p_axis_source, p_axis_stop, p_axis_discrete, p_axis_value120};

static void destroy_toplevel(Toplevel *t)
{
    xdg_toplevel_destroy(t->tl);
    xdg_surface_destroy(t->xs);
    wl_surface_destroy(t->surf);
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

// Run the app until it has been asked to close n times.
static bool wait_closes(Viewer *v, App *a, const TlState &s, int n)
{
    for (const long end = now_ms() + 5000; s.closes < n && now_ms() < end;) pump(a, v, 20);
    return s.closes == n;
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
        const std::vector<uint32_t> caps = {
            XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE, XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN,
            XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE, XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU};
        CHECK(s.caps_before_configure && s.caps == caps,
              "4: wm_capabilities (%zu, before configure %d), want maximize, fullscreen, minimize, "
              "window menu",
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
    // 7. Parents
    {
        auto parent_msg = [&](Viewer *vw, uint32_t child, uint32_t *parent, int ms = 2000) {
            return viewer_wait(
                vw, &a,
                [&](const Msg &m) {
                    if (m.type != XWM_MSG_SURFACE_PARENT ||
                        payload<xwm_surface_parent>(m).surface_id != child)
                        return false;
                    *parent = payload<xwm_surface_parent>(m).parent_id;
                    return true;
                },
                ms);
        };
        Toplevel p2, dlg;
        TlState  sp, sd;
        CHECK(make_toplevel(&a, &p2, &sp) && make_toplevel(&a, &dlg, &sd), "7: toplevels");
        draw(&a, &p2, 40, 40);
        const uint32_t pid = wait_new(&v, &a);
        xdg_toplevel_set_parent(dlg.tl, t.tl);
        draw(&a, &dlg, 20, 20);
        const uint32_t did    = wait_new(&v, &a);
        uint32_t       parent = 0;
        CHECK(did && parent_msg(&v, did, &parent) && parent == id,
              "7: dialog's SURFACE_PARENT %u, want %u", parent, id);
        xdg_toplevel_set_parent(dlg.tl, p2.tl);
        wl_display_flush(a.dpy);
        CHECK(parent_msg(&v, did, &parent) && parent == pid, "7: changed parent %u, want %u",
              parent, pid);
        {
            Viewer late, old;
            CHECK(viewer_connect(&late, argv[1]) && viewer_connect(&old, argv[1], 23),
                  "7: late viewers");
            CHECK(parent_msg(&late, did, &parent) && parent == pid, "7: late viewer's parent %u",
                  parent);
            CHECK(!parent_msg(&old, did, &parent, 300), "7: a viewer at 23 got SURFACE_PARENT");
            viewer_close(&late);
            viewer_close(&old);
        }
        xdg_toplevel_set_parent(p2.tl, t.tl); // t <- p2 <- dlg
        wl_display_flush(a.dpy);
        CHECK(parent_msg(&v, pid, &parent) && parent == id, "7: p2's parent %u", parent);
        destroy_toplevel(&p2); // dlg gets p2's parent
        wl_display_flush(a.dpy);
        CHECK(parent_msg(&v, did, &parent) && parent == id,
              "7: after its parent went, the dialog's parent is %u, want %u", parent, id);
        xdg_toplevel_set_parent(dlg.tl, nullptr);
        wl_display_flush(a.dpy);
        CHECK(parent_msg(&v, did, &parent) && parent == 0, "7: unset parent %u", parent);
        destroy_toplevel(&dlg);
    }
    {
        App      e;
        Toplevel x1, x2;
        TlState  s1, s2;
        e.wm_version = 6;
        CHECK(app_open(&e) && make_toplevel(&e, &x1, &s1) && make_toplevel(&e, &x2, &s2), "7: app");
        xdg_toplevel_set_parent(x2.tl, x1.tl);
        xdg_toplevel_set_parent(x1.tl, x2.tl);
        CHECK(app_protocol_error(&e, &xdg_toplevel_interface, XDG_TOPLEVEL_ERROR_INVALID_PARENT),
              "7: a loop isn't invalid_parent");
        app_close(&e);
    }

    // 9. Closing: the app is asked, and decides
    {
        Toplevel other;
        TlState  os;
        CHECK(make_toplevel(&a, &other, &os), "9: toplevel");
        draw(&a, &other, 32, 32);
        const uint32_t oid = wait_new(&v, &a);
        CHECK(oid != 0, "9: no SURFACE_NEW");
        Viewer second; // not the primary
        CHECK(viewer_connect(&second, argv[1]), "9: second viewer connect");
        // The first two do nothing.  The server handles a viewer's messages in
        // order, so the third arriving says they have been.
        xwm_surface_close c{oid};
        viewer_send(&v, XWM_MSG_SURFACE_CLOSE, &c, sizeof(c) - 1);
        c.surface_id = 0x7fffffff;
        viewer_send(&v, XWM_MSG_SURFACE_CLOSE, &c, sizeof(c));
        c.surface_id = oid;
        viewer_send(&v, XWM_MSG_SURFACE_CLOSE, &c, sizeof(c));
        CHECK(wait_closes(&v, &a, os, 1), "9: primary: %d close(s)", os.closes);
        viewer_send(&second, XWM_MSG_SURFACE_CLOSE, &c, sizeof(c));
        CHECK(wait_closes(&v, &a, os, 2), "9: second viewer: %d close(s), want 2", os.closes);

        // A viewer at 27 doesn't have the message.  The answer to its next one
        // says that the server is past it.
        Viewer older;
        CHECK(viewer_connect(&older, argv[1], 27), "9: viewer at 27 connect");
        viewer_send(&older, XWM_MSG_SURFACE_CLOSE, &c, sizeof(c));
        xwm_sel_request req{};
        req.request_id = 1;
        snprintf(req.mime, sizeof(req.mime), "text/plain");
        viewer_send(&older, XWM_MSG_SEL_REQ, &req, sizeof(req));
        CHECK(viewer_wait_type(&older, &a, XWM_MSG_SEL_DATA, 5000), "9: no SEL_DATA");
        wl_display_roundtrip(a.dpy);
        CHECK(os.closes == 2 && s.closes == 0,
              "9: %d close(s), and %d for the other window, want 2 and 0", os.closes, s.closes);
        viewer_close(&older);

        // It ignored them, so its window is still there
        draw(&a, &other, 40, 30);
        CHECK(wait_for(&v, &a, XWM_MSG_FRAME, oid), "9: no FRAME after the app ignored a close");
        destroy_toplevel(&other);
        wl_display_flush(a.dpy);
        CHECK(wait_for(&v, &a, XWM_MSG_SURFACE_DEL, oid), "9: no SURFACE_DEL");
        viewer_close(&second);
        pump(&a, &v, 50);
    }

    // 8. The window menu, after a press
    {
        wl_pointer *ptr = wl_seat_get_pointer(a.seat);
        wl_pointer_add_listener(ptr, &p_listener, nullptr);
        wl_display_roundtrip(a.dpy);
        xwm_input_ptr p{};
        p.surface_id = id;
        p.event_type = XWM_PTR_ENTER;
        p.x = p.y = wl_fixed_from_int(5);
        viewer_send(&v, XWM_MSG_INPUT_PTR, &p, sizeof(p));
        p.event_type   = XWM_PTR_BUTTON;
        p.button       = 0x111;
        p.button_state = WL_POINTER_BUTTON_STATE_PRESSED;
        viewer_send(&v, XWM_MSG_INPUT_PTR, &p, sizeof(p));
        press_serial = 0;
        for (int i = 0; i < 100 && !press_serial; ++i) pump(&a, &v, 20);
        CHECK(press_serial, "8: no press");
        xdg_toplevel_show_window_menu(t.tl, a.seat, press_serial + 1000, 1, 2); // not a press
        xdg_toplevel_show_window_menu(t.tl, a.seat, press_serial, 10, 12);
        wl_display_flush(a.dpy);
        Msg m;
        CHECK(viewer_wait(
                  &v, &a, [&](const Msg &x) { return x.type == XWM_MSG_SURFACE_WINDOW_MENU; }, 2000,
                  &m),
              "8: no SURFACE_WINDOW_MENU");
        const auto wm = payload<xwm_surface_window_menu>(m);
        CHECK(wm.surface_id == id && wm.x == 10 && wm.y == 12,
              "8: SURFACE_WINDOW_MENU %u at %d,%d, want %u at 10,12 (once)", wm.surface_id, wm.x,
              wm.y, id);
        p.button_state = WL_POINTER_BUTTON_STATE_RELEASED;
        viewer_send(&v, XWM_MSG_INPUT_PTR, &p, sizeof(p));
        pump(&a, &v, 50);
        // Destroy only the local proxy. Detaching the viewer will send
        // leave/frame to it, which libwayland discards without a callback.
        wl_pointer_destroy(ptr);
    }

    viewer_close(&v);

    // Make the app fd readable before reconnecting. The viewer wait must
    // still service its socket even if no live Wayland object gets an event.
    pollfd app_fd{wl_display_get_fd(a.dpy), POLLIN, 0};
    CHECK(poll(&app_fd, 1, 2000) > 0 && (app_fd.revents & POLLIN),
          "8: no pointer events on detach");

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
