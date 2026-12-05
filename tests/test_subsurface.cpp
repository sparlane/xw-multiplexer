/*
 * test_subsurface: wl_subsurface as an app and a viewer see it.
 *
 *  1. A sub-surface of a mapped toplevel reaches the viewer as a popup-role
 *     surface whose parent is the toplevel, at (0,0).
 *  2. wl_subsurface.set_position is double-buffered: nothing changes on the
 *     sub-surface's own commit; the parent's commit sends POPUP_POSITION.
 *  3. Destroying the wl_subsurface unmaps the surface (SURFACE_DEL), and a
 *     later commit on the bare wl_surface shows nothing.
 *  4. Protocol errors (own connections): a surface as its own parent, and a
 *     parent that is a descendant of the surface (bad_parent); a surface
 *     that already has an xdg_surface (bad_surface).
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_subsurface <viewer-socket-path>
 */
#define TEST_NAME "test_subsurface"
#include "harness.hpp"

static Viewer viewer;

static void expect_error(App *a, const wl_interface *iface, uint32_t code, const char *what)
{
    CHECK(app_protocol_error(a, iface, code), "%s: expected %s error %u", what, iface->name, code);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    CHECK(viewer_connect(&viewer, argv[1]), "viewer connect");

    App a;
    if (!app_open(&a)) {
        fprintf(stderr, "test_subsurface: can't connect the app\n");
        return 1;
    }

    // A mapped toplevel
    Toplevel t;
    CHECK(map_toplevel(&a, &t, 100, 80, "subsurface"), "toplevel configured");
    wl_surface *top = t.surf;
    Msg         m;
    uint32_t    top_id = 0;
    CHECK(viewer_wait_type(&viewer, &a, XWM_MSG_SURFACE_NEW, 2000, &m), "toplevel SURFACE_NEW");
    top_id = payload<xwm_surface_new>(m).surface_id;

    // 1. Sub-surface: announced with the toplevel as its parent, at (0,0)
    wl_surface    *child = wl_compositor_create_surface(a.comp);
    wl_subsurface *ss    = wl_subcompositor_get_subsurface(a.sub, child, top);
    wl_subsurface_set_desync(ss);
    wl_surface_attach(child, make_buffer(&a, 20, 10, 0xff00ff00), 0, 0);
    wl_surface_commit(child);
    wl_surface_commit(top);
    CHECK(viewer_wait_type(&viewer, &a, XWM_MSG_SURFACE_NEW, 2000, &m), "sub-surface SURFACE_NEW");
    auto sn = payload<xwm_surface_new>(m);
    CHECK(sn.role == XWM_SURFACE_ROLE_POPUP && sn.parent_id == top_id && sn.popup_x == 0 &&
              sn.popup_y == 0,
          "sub-surface announced as role %u parent %u at %d,%d (want 2, %u, 0,0)", sn.role,
          sn.parent_id, sn.popup_x, sn.popup_y, top_id);
    const uint32_t child_id = sn.surface_id;

    // 2. set_position waits for the parent's commit
    auto is_pos = [&](const Msg &x) {
        return x.type == XWM_MSG_POPUP_POSITION &&
               payload<xwm_popup_position>(x).surface_id == child_id;
    };
    wl_subsurface_set_position(ss, 20, 30);
    wl_surface_commit(child);
    CHECK(!viewer_wait(&viewer, &a, is_pos, 300), "POPUP_POSITION before the parent's commit");
    wl_surface_commit(top);
    CHECK(viewer_wait(&viewer, &a, is_pos, 2000, &m), "POPUP_POSITION after the parent's commit");
    auto pp = payload<xwm_popup_position>(m);
    CHECK(pp.x == 20 && pp.y == 30, "position %d,%d (want 20,30)", pp.x, pp.y);
    // Setting the same position again sends nothing
    wl_subsurface_set_position(ss, 20, 30);
    wl_surface_commit(top);
    CHECK(!viewer_wait(&viewer, &a, is_pos, 300), "POPUP_POSITION for an unchanged position");

    // 3. Destroying the wl_subsurface unmaps the surface
    wl_subsurface_destroy(ss);
    CHECK(viewer_wait(
              &viewer, &a,
              [&](const Msg &x) {
                  return x.type == XWM_MSG_SURFACE_DEL &&
                         payload<xwm_surface_del>(x).surface_id == child_id;
              },
              2000),
          "SURFACE_DEL when the wl_subsurface is destroyed");
    wl_surface_attach(child, make_buffer(&a, 20, 10, 0xffffffff), 0, 0);
    wl_surface_commit(child);
    CHECK(!viewer_wait(
              &viewer, &a,
              [&](const Msg &x) {
                  return x.type == XWM_MSG_SURFACE_NEW &&
                         payload<xwm_surface_new>(x).surface_id == child_id;
              },
              300),
          "a role-less surface reappeared after its commit");
    app_close(&a);

    // 4. Protocol errors
    {
        App e;
        CHECK(app_open(&e), "connect");
        wl_surface *s = wl_compositor_create_surface(e.comp);
        wl_subcompositor_get_subsurface(e.sub, s, s);
        expect_error(&e, &wl_subcompositor_interface, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                     "own parent");
        app_close(&e);
    }
    {
        App e;
        CHECK(app_open(&e), "connect");
        wl_surface *s1 = wl_compositor_create_surface(e.comp);
        wl_surface *s2 = wl_compositor_create_surface(e.comp);
        wl_surface *s3 = wl_compositor_create_surface(e.comp);
        wl_subcompositor_get_subsurface(e.sub, s2, s1); // s1 > s2
        wl_subcompositor_get_subsurface(e.sub, s3, s2); // s1 > s2 > s3
        wl_subcompositor_get_subsurface(e.sub, s1, s3); // cycle
        expect_error(&e, &wl_subcompositor_interface, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                     "descendant as parent");
        app_close(&e);
    }
    {
        App e;
        CHECK(app_open(&e), "connect");
        wl_surface *s1 = wl_compositor_create_surface(e.comp);
        wl_surface *s2 = wl_compositor_create_surface(e.comp);
        xdg_wm_base_get_xdg_surface(e.wm, s2);
        wl_subcompositor_get_subsurface(e.sub, s2, s1);
        expect_error(&e, &wl_subcompositor_interface, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                     "surface with an xdg_surface");
        app_close(&e);
    }

    viewer_close(&viewer);
    if (failures) return 1;
    printf("test_subsurface: OK\n");
    return 0;
}
