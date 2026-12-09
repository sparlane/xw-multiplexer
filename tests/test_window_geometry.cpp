/*
 * test_window_geometry: a toplevel's window geometry and size limits reach
 * viewers (SURFACE_GEOMETRY, SURFACE_SIZE_LIMITS), in the units of the
 * image they show.
 *
 *  1. An app drawing its title bar in a sub-surface above its main surface
 *     (as foot does) sets a geometry with a negative y: a viewer at 19 gets
 *     it after SURFACE_NEW and before the first FRAME, outside the image;
 *     a viewer at 18 gets none.
 *  2. A new buffer with the same geometry sends no SURFACE_GEOMETRY.
 *  3. A new geometry (with its buffer) is sent before that buffer's FRAME.
 *  4. A geometry inside a scale-2 buffer: the image is cropped to it, so
 *     it is the whole image, in logical units.
 *  5. A late viewer gets the current geometry after SURFACE_NEW, before
 *     its FRAME.
 *  6. A toplevel without a geometry sends none.
 *  7. Size limits (set_min_size/set_max_size) reach a viewer at 20 before
 *     the FRAME of the commit that applies them; a viewer at 18 gets none;
 *     unchanged ones aren't resent; a late viewer gets them before its
 *     FRAME; clearing them sends zeros.
 *  8. A negative size, or a minimum above the maximum when committed, is
 *     xdg_toplevel.invalid_size.
 *  9. Pointer coordinates go from the image to the surface by the crop:
 *     a geometry reaching above the buffer doesn't move the image, a
 *     scale-2 geometry inside it does (in logical units).
 * 10. set_window_geometry is double-buffered: a popup committed before
 *     its parent's next commit is placed against the old geometry; the
 *     parent's commit applies it.  A size that isn't positive is
 *     xdg_surface.invalid_size.
 * 11. A popup whose geometry reaches outside its buffer (sub-surfaces
 *     around it): viewers get its image placed where the image is (the
 *     geometry's position plus the geometry's offset into the image), and a
 *     viewer at 23 its geometry in image coordinates (one at 18 none).
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_window_geometry <viewer-socket-path>
 */
#define TEST_NAME "test_window_geometry"
#include "harness.hpp"

// A toplevel whose geometry (if `geom`) is set before its first buffer.
static bool map_with_geometry(App *a, Toplevel *t, int w, int h, int32_t scale, bool geom,
                              int32_t gx, int32_t gy, int32_t gw, int32_t gh)
{
    t->surf = wl_compositor_create_surface(a->comp);
    t->xs   = xdg_wm_base_get_xdg_surface(a->wm, t->surf);
    t->tl   = xdg_surface_get_toplevel(t->xs);
    xdg_surface_add_listener(t->xs, &harness_xs_listener, t);
    if (geom) xdg_surface_set_window_geometry(t->xs, gx, gy, gw, gh);
    wl_surface_commit(t->surf);
    wl_display_roundtrip(a->dpy);
    if (!t->configured_serial) return false;
    wl_surface_set_buffer_scale(t->surf, scale);
    wl_surface_attach(t->surf, make_buffer(a, w, h, 0xff336699), 0, 0);
    wl_surface_commit(t->surf);
    return wl_display_flush(a->dpy) >= 0;
}

// What a viewer got for surface `id` up to (and including) its next FRAME:
// whether a SURFACE_GEOMETRY came before it, and the last one.
struct Before {
    bool                    frame = false;
    bool                    geom  = false;
    xwm_surface_geometry    g{};
    bool                    lim = false; // SURFACE_SIZE_LIMITS, the last in l
    xwm_surface_size_limits l{};
};
static Before until_frame(Viewer *v, App *a, uint32_t id)
{
    Before b;
    viewer_wait(
        v, a,
        [&](const Msg &m) {
            if (m.type == XWM_MSG_SURFACE_GEOMETRY &&
                payload<xwm_surface_geometry>(m).surface_id == id) {
                b.geom = true;
                b.g    = payload<xwm_surface_geometry>(m);
            }
            if (m.type == XWM_MSG_SURFACE_SIZE_LIMITS &&
                payload<xwm_surface_size_limits>(m).surface_id == id) {
                b.lim = true;
                b.l   = payload<xwm_surface_size_limits>(m);
            }
            if (m.type == XWM_MSG_FRAME && payload<xwm_frame>(m).surface_id == id) b.frame = true;
            return b.frame;
        },
        2000);
    return b;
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

static bool lim_is(const xwm_surface_size_limits &l, int32_t mw, int32_t mh, int32_t xw, int32_t xh)
{
    return l.min_width == mw && l.min_height == mh && l.max_width == xw && l.max_height == xh;
}

// A new buffer for t (w x h), committed.
static void redraw(App *a, Toplevel *t, int w, int h)
{
    wl_surface_attach(t->surf, make_buffer(a, w, h, 0xff778899), 0, 0);
    wl_surface_damage(t->surf, 0, 0, w, h);
    wl_surface_commit(t->surf);
}

static double ptr_x = -1, ptr_y = -1;
static int    ptr_events = 0;
static void   p_enter(void *, wl_pointer *, uint32_t, wl_surface *, wl_fixed_t x, wl_fixed_t y)
{
    ptr_x = wl_fixed_to_double(x);
    ptr_y = wl_fixed_to_double(y);
    ptr_events++;
}
static void p_leave(void *, wl_pointer *, uint32_t, wl_surface *) {}
static void p_motion(void *, wl_pointer *, uint32_t, wl_fixed_t x, wl_fixed_t y)
{
    p_enter(nullptr, nullptr, 0, nullptr, x, y);
}
static void p_button(void *, wl_pointer *, uint32_t, uint32_t, uint32_t, uint32_t) {}
static void p_axis(void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {}
static void p_frame(void *, wl_pointer *) {}
static void p_axis_source(void *, wl_pointer *, uint32_t) {}
static void p_axis_stop(void *, wl_pointer *, uint32_t, uint32_t) {}
static void p_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) {}
static void p_axis_value120(void *, wl_pointer *, uint32_t, int32_t) {}
static const wl_pointer_listener p_listener = {
    p_enter, p_leave,       p_motion,    p_button,        p_axis,
    p_frame, p_axis_source, p_axis_stop, p_axis_discrete, p_axis_value120};

// A pointer enter at image (x, y) of surface id: where the app gets it.
static bool enter_at(Viewer *v, App *a, uint32_t id, double x, double y)
{
    xwm_input_ptr p{};
    p.surface_id = id;
    p.event_type = XWM_PTR_ENTER;
    p.x          = wl_fixed_from_double(x);
    p.y          = wl_fixed_from_double(y);
    ptr_events   = 0;
    viewer_send(v, XWM_MSG_INPUT_PTR, &p, sizeof(p));
    for (int i = 0; i < 100 && !ptr_events; ++i) {
        Msg m;
        viewer_next(v, a, &m, 20); // dispatches the app meanwhile
    }
    return ptr_events > 0;
}

static bool geom_is(const xwm_surface_geometry &g, int32_t x, int32_t y, int32_t w, int32_t h)
{
    return g.x == x && g.y == y && g.width == w && g.height == h;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    Viewer v, old;
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");
    CHECK(viewer_connect(&old, argv[1], 18), "viewer at 18 connect");
    App a;
    if (!app_open(&a)) {
        fprintf(stderr, TEST_NAME ": FAIL: can't connect the app\n");
        return 1;
    }

    // 1. Title bar above the main surface: geometry (0,-10) 64x58
    Toplevel t;
    CHECK(map_with_geometry(&a, &t, 64, 48, 1, true, 0, -10, 64, 58), "toplevel");
    wl_surface *title = wl_compositor_create_surface(a.comp);
    wl_subsurface_set_position(wl_subcompositor_get_subsurface(a.sub, title, t.surf), 0, -10);
    wl_surface_attach(title, make_buffer(&a, 64, 10, 0xff202020), 0, 0);
    wl_surface_commit(title);
    wl_surface_commit(t.surf);
    const uint32_t id = wait_new(&v, &a);
    CHECK(id != 0, "1: no SURFACE_NEW");
    Before b = until_frame(&v, &a, id);
    CHECK(b.frame && b.geom, "1: SURFACE_GEOMETRY before the first FRAME (frame %d, geometry %d)",
          b.frame, b.geom);
    CHECK(geom_is(b.g, 0, -10, 64, 58), "1: geometry %d,%d %dx%d, want 0,-10 64x58", b.g.x, b.g.y,
          b.g.width, b.g.height);
    CHECK(wait_new(&old, &a) == id, "1: viewer at 18: no SURFACE_NEW");
    b = until_frame(&old, &a, id);
    CHECK(b.frame && !b.geom, "1: viewer at 18 got SURFACE_GEOMETRY");

    // 2. Same geometry, new buffer: no SURFACE_GEOMETRY
    wl_surface_attach(t.surf, make_buffer(&a, 64, 48, 0xff112233), 0, 0);
    wl_surface_damage(t.surf, 0, 0, 64, 48);
    wl_surface_commit(t.surf);
    b = until_frame(&v, &a, id);
    CHECK(b.frame && !b.geom, "2: unchanged geometry sent again");

    // 3. A resize: new geometry and buffer
    xdg_surface_set_window_geometry(t.xs, 0, -10, 80, 70);
    wl_surface_attach(t.surf, make_buffer(&a, 80, 60, 0xff445566), 0, 0);
    wl_surface_damage(t.surf, 0, 0, 80, 60);
    wl_surface_commit(t.surf);
    b = until_frame(&v, &a, id);
    CHECK(b.frame && b.geom && geom_is(b.g, 0, -10, 80, 70),
          "3: new geometry (%d) %d,%d %dx%d, want 0,-10 80x70 before the FRAME", b.geom, b.g.x,
          b.g.y, b.g.width, b.g.height);

    // 4. Shadows around the window, scale 2: the image is the geometry
    Toplevel t2;
    CHECK(map_with_geometry(&a, &t2, 96, 76, 2, true, 4, 4, 40, 30), "scale-2 toplevel");
    const uint32_t id2 = wait_new(&v, &a);
    b                  = until_frame(&v, &a, id2);
    CHECK(b.frame && b.geom && geom_is(b.g, 0, 0, 40, 30),
          "4: scale-2 geometry (%d) %d,%d %dx%d, want 0,0 40x30", b.geom, b.g.x, b.g.y, b.g.width,
          b.g.height);

    // 5. A late viewer: the current geometry before its frame
    Viewer late;
    CHECK(viewer_connect(&late, argv[1]), "late viewer connect");
    {
        bool                 got_new = false, got_geom = false, frame = false;
        xwm_surface_geometry g{};
        viewer_wait(
            &late, &a,
            [&](const Msg &m) {
                if (m.type == XWM_MSG_SURFACE_NEW && payload<xwm_surface_new>(m).surface_id == id)
                    got_new = true;
                if (got_new && m.type == XWM_MSG_SURFACE_GEOMETRY &&
                    payload<xwm_surface_geometry>(m).surface_id == id) {
                    got_geom = true;
                    g        = payload<xwm_surface_geometry>(m);
                }
                if (got_new && m.type == XWM_MSG_FRAME && payload<xwm_frame>(m).surface_id == id)
                    frame = true;
                return frame;
            },
            2000);
        CHECK(frame && got_geom && geom_is(g, 0, -10, 80, 70),
              "5: late viewer: geometry (%d) %d,%d %dx%d before its FRAME, want 0,-10 80x70",
              got_geom, g.x, g.y, g.width, g.height);
    }
    viewer_close(&late);

    // 6. No geometry, none sent
    Toplevel t3;
    CHECK(map_with_geometry(&a, &t3, 32, 32, 1, false, 0, 0, 0, 0), "plain toplevel");
    const uint32_t id3 = wait_new(&v, &a);
    b                  = until_frame(&v, &a, id3);
    CHECK(b.frame && !b.geom, "6: a toplevel without geometry got SURFACE_GEOMETRY");
    CHECK(!b.lim, "6: a toplevel without size limits got SURFACE_SIZE_LIMITS");

    // 7. Size limits on the first window, applied by the commit
    xdg_toplevel_set_min_size(t.tl, 40, 30);
    xdg_toplevel_set_max_size(t.tl, 400, 0);
    redraw(&a, &t, 80, 60);
    b = until_frame(&v, &a, id);
    CHECK(b.frame && b.lim && lim_is(b.l, 40, 30, 400, 0),
          "7: limits (%d) min %dx%d max %dx%d before the FRAME, want 40x30, 400x0", b.lim,
          b.l.min_width, b.l.min_height, b.l.max_width, b.l.max_height);
    b = until_frame(&old, &a, id);
    CHECK(b.frame && !b.lim, "7: a viewer at 18 got SURFACE_SIZE_LIMITS");
    redraw(&a, &t, 80, 60);
    b = until_frame(&v, &a, id);
    CHECK(b.frame && !b.lim, "7: unchanged limits sent again");
    {
        Viewer late2;
        CHECK(viewer_connect(&late2, argv[1]), "7: late viewer connect");
        bool                    got_new = false, got_lim = false, frame = false;
        xwm_surface_size_limits l{};
        viewer_wait(
            &late2, &a,
            [&](const Msg &m) {
                if (m.type == XWM_MSG_SURFACE_NEW && payload<xwm_surface_new>(m).surface_id == id)
                    got_new = true;
                if (got_new && m.type == XWM_MSG_SURFACE_SIZE_LIMITS &&
                    payload<xwm_surface_size_limits>(m).surface_id == id) {
                    got_lim = true;
                    l       = payload<xwm_surface_size_limits>(m);
                }
                if (got_new && m.type == XWM_MSG_FRAME && payload<xwm_frame>(m).surface_id == id)
                    frame = true;
                return frame;
            },
            2000);
        CHECK(frame && got_lim && lim_is(l, 40, 30, 400, 0),
              "7: late viewer: limits (%d) before its FRAME", got_lim);
        viewer_close(&late2);
    }
    xdg_toplevel_set_min_size(t.tl, 0, 0);
    xdg_toplevel_set_max_size(t.tl, 0, 0);
    redraw(&a, &t, 80, 60);
    b = until_frame(&v, &a, id);
    CHECK(b.frame && b.lim && lim_is(b.l, 0, 0, 0, 0), "7: cleared limits not sent (%d)", b.lim);

    // 8. Errors, each on its own connection
    {
        App      e;
        Toplevel et;
        CHECK(app_open(&e) && map_with_geometry(&e, &et, 32, 32, 1, false, 0, 0, 0, 0), "8: app");
        xdg_toplevel_set_min_size(et.tl, -1, 10);
        CHECK(app_protocol_error(&e, &xdg_toplevel_interface, XDG_TOPLEVEL_ERROR_INVALID_SIZE),
              "8: a negative min size isn't invalid_size");
        app_close(&e);
    }
    {
        App      e;
        Toplevel et;
        CHECK(app_open(&e) && map_with_geometry(&e, &et, 32, 32, 1, false, 0, 0, 0, 0), "8: app");
        xdg_toplevel_set_min_size(et.tl, 100, 10);
        xdg_toplevel_set_max_size(et.tl, 50, 0);
        wl_display_roundtrip(e.dpy);
        CHECK(wl_display_get_error(e.dpy) == 0, "8: an uncommitted min > max is already an error");
        wl_surface_commit(et.surf);
        CHECK(app_protocol_error(&e, &xdg_toplevel_interface, XDG_TOPLEVEL_ERROR_INVALID_SIZE),
              "8: a committed min > max isn't invalid_size");
        app_close(&e);
    }

    // 9. Pointer coordinates
    wl_pointer *ptr = wl_seat_get_pointer(a.seat);
    wl_pointer_add_listener(ptr, &p_listener, nullptr);
    wl_display_roundtrip(a.dpy);
    CHECK(enter_at(&v, &a, id, 5, 5) && ptr_x == 5 && ptr_y == 5,
          "9: enter at image 5,5 of a window with a title bar above reached %.2f,%.2f (want 5,5)",
          ptr_x, ptr_y);
    CHECK(enter_at(&v, &a, id2, 1, 1) && ptr_x == 5 && ptr_y == 5,
          "9: enter at image 1,1 of the scale-2 window reached %.2f,%.2f (want 5,5)", ptr_x, ptr_y);

    // 10. Double-buffered geometry: t3 (32x32, none yet) gets one, not
    // committed; a popup at its top-left is placed against the surface.
    xdg_surface_set_window_geometry(t3.xs, 4, 4, 20, 20);
    {
        xdg_positioner *pos = xdg_wm_base_create_positioner(a.wm);
        xdg_positioner_set_size(pos, 10, 10);
        xdg_positioner_set_anchor_rect(pos, 0, 0, 1, 1);
        xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        Toplevel pop; // its xdg_surface and configure serial
        pop.surf = wl_compositor_create_surface(a.comp);
        pop.xs   = xdg_wm_base_get_xdg_surface(a.wm, pop.surf);
        xdg_surface_add_listener(pop.xs, &harness_xs_listener, &pop);
        xdg_popup *popup = xdg_surface_get_popup(pop.xs, t3.xs, pos);
        xdg_positioner_destroy(pos);
        wl_surface_commit(pop.surf);
        // The primary viewer is asked to place it first (POPUP_PLACE);
        // it doesn't answer, so the server places it after 250 ms.
        for (int i = 0; i < 100 && !pop.configured_serial; ++i) {
            Msg m;
            viewer_next(&v, &a, &m, 20);
        }
        CHECK(pop.configured_serial, "10: popup not configured");
        wl_surface_attach(pop.surf, make_buffer(&a, 10, 10, 0xffaa0000), 0, 0);
        wl_surface_commit(pop.surf);
        Msg m;
        CHECK(viewer_wait(
                  &v, &a,
                  [](const Msg &x) {
                      return x.type == XWM_MSG_SURFACE_NEW &&
                             payload<xwm_surface_new>(x).role == XWM_SURFACE_ROLE_POPUP;
                  },
                  2000, &m),
              "10: no SURFACE_NEW for the popup");
        const auto pn = payload<xwm_surface_new>(m);
        CHECK(pn.popup_x == 0 && pn.popup_y == 0,
              "10: popup at %d,%d before the parent's commit (want 0,0: geometry not applied)",
              pn.popup_x, pn.popup_y);
        // The parent's commit applies the geometry (and crops to it).
        redraw(&a, &t3, 32, 32);
        b = until_frame(&v, &a, id3);
        CHECK(b.frame && b.geom && geom_is(b.g, 0, 0, 20, 20),
              "10: committed geometry (%d) %d,%d %dx%d, want 0,0 20x20", b.geom, b.g.x, b.g.y,
              b.g.width, b.g.height);
        CHECK(enter_at(&v, &a, id3, 1, 1) && ptr_x == 5 && ptr_y == 5,
              "10: enter at image 1,1 reached %.2f,%.2f (want 5,5)", ptr_x, ptr_y);
        xdg_popup_destroy(popup);
        xdg_surface_destroy(pop.xs);
        wl_surface_destroy(pop.surf);
    }
    {
        App      e;
        Toplevel et;
        CHECK(app_open(&e) && map_with_geometry(&e, &et, 32, 32, 1, false, 0, 0, 0, 0), "10: app");
        xdg_surface_set_window_geometry(et.xs, 0, 0, 0, 10);
        CHECK(app_protocol_error(&e, &xdg_surface_interface, XDG_SURFACE_ERROR_INVALID_SIZE),
              "10: a zero-width geometry isn't invalid_size");
        app_close(&e);
    }

    // 11. A popup with a geometry reaching 3,2 outside its 17x12 buffer, at
    // the top-left of t3's geometry (t3's image is cropped to it)
    {
        xdg_positioner *pos = xdg_wm_base_create_positioner(a.wm);
        xdg_positioner_set_size(pos, 20, 14);
        xdg_positioner_set_anchor_rect(pos, 0, 0, 1, 1);
        xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        Toplevel pop;
        pop.surf = wl_compositor_create_surface(a.comp);
        pop.xs   = xdg_wm_base_get_xdg_surface(a.wm, pop.surf);
        xdg_surface_add_listener(pop.xs, &harness_xs_listener, &pop);
        xdg_popup *popup = xdg_surface_get_popup(pop.xs, t3.xs, pos);
        xdg_positioner_destroy(pos);
        xdg_surface_set_window_geometry(pop.xs, -3, -2, 20, 14);
        wl_surface_commit(pop.surf);
        for (int i = 0; i < 100 && !pop.configured_serial; ++i) {
            Msg m;
            viewer_next(&v, &a, &m, 20);
        }
        CHECK(pop.configured_serial, "11: popup not configured");
        wl_surface_attach(pop.surf, make_buffer(&a, 17, 12, 0xff00aa00), 0, 0);
        wl_surface_commit(pop.surf);
        wl_display_flush(a.dpy);
        Msg  m;
        bool geom = false;
        CHECK(viewer_wait(
                  &v, &a,
                  [&](const Msg &x) {
                      if (x.type == XWM_MSG_SURFACE_NEW &&
                          payload<xwm_surface_new>(x).role == XWM_SURFACE_ROLE_POPUP)
                          m = x;
                      if (m.type && x.type == XWM_MSG_SURFACE_GEOMETRY &&
                          payload<xwm_surface_geometry>(x).surface_id ==
                              payload<xwm_surface_new>(m).surface_id) {
                          geom   = true;
                          auto g = payload<xwm_surface_geometry>(x);
                          CHECK(geom_is(g, -3, -2, 20, 14), "11: popup geometry %d,%d %dx%d", g.x,
                                g.y, g.width, g.height);
                      }
                      return m.type && x.type == XWM_MSG_FRAME &&
                             payload<xwm_frame>(x).surface_id ==
                                 payload<xwm_surface_new>(m).surface_id;
                  },
                  2000),
              "11: no SURFACE_NEW and FRAME for the popup");
        const auto pn = payload<xwm_surface_new>(m);
        CHECK(pn.popup_x == 3 && pn.popup_y == 2, "11: popup image at %d,%d, want 3,2", pn.popup_x,
              pn.popup_y);
        CHECK(geom, "11: no SURFACE_GEOMETRY for the popup");
        bool old_geom = false;
        viewer_wait(
            &old, &a,
            [&](const Msg &x) {
                old_geom |= x.type == XWM_MSG_SURFACE_GEOMETRY &&
                            payload<xwm_surface_geometry>(x).surface_id == pn.surface_id;
                return x.type == XWM_MSG_FRAME && payload<xwm_frame>(x).surface_id == pn.surface_id;
            },
            2000);
        CHECK(!old_geom, "11: a viewer at 18 got the popup's geometry");
        xdg_popup_destroy(popup);
        xdg_surface_destroy(pop.xs);
        wl_surface_destroy(pop.surf);
    }

    wl_pointer_destroy(ptr);
    viewer_close(&v);
    viewer_close(&old);
    app_close(&a);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
