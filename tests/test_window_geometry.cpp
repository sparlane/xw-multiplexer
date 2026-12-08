/*
 * test_window_geometry: a toplevel's window geometry reaches viewers as
 * SURFACE_GEOMETRY, in the coordinates of the image they show.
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
    bool                 frame = false;
    bool                 geom  = false;
    xwm_surface_geometry g{};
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

    viewer_close(&v);
    viewer_close(&old);
    app_close(&a);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
