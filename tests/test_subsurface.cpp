/*
 * test_subsurface: wl_subsurface as an app and a viewer see it.
 *
 *  1. A sub-surface of a mapped toplevel reaches the viewer as a popup-role
 *     surface whose parent is the toplevel, at (0,0).
 *  2. wl_subsurface.set_position is double-buffered: nothing changes on the
 *     sub-surface's own commit; the parent's commit sends POPUP_POSITION.
 *  3. Destroying the wl_subsurface unmaps the surface (SURFACE_DEL), and a
 *     later commit on the bare wl_surface shows nothing.
 *  4. Synchronized mode (the default): a sub-surface's commits, buffer and
 *     frame callbacks included, take effect with its parent's commit; a
 *     desynchronized sub-surface of a synchronized one is still cached until
 *     the toplevel commits; after set_desync the cache stays until the
 *     sub-surface's own next commit, which applies it.
 *  5. A buffer destroyed after attach (pending or cached) is never read.
 *  6. Stacking: place_above/place_below take effect on the parent's commit
 *     (SURFACE_STACK: bottom to top, the parent's id where it is), an
 *     unchanged order sends nothing, a late viewer gets the order, a new
 *     sub-surface is added on top at once (and reported), and a
 *     viewer at protocol 14 never gets SURFACE_STACK.
 *  7. Protocol errors (own connections): a surface as its own parent, and a
 *     parent that is a descendant of the surface (bad_parent); a surface
 *     that already has an xdg_surface (bad_surface).
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_subsurface <viewer-socket-path>
 */
#define TEST_NAME "test_subsurface"
#include "harness.hpp"

#include <string>
#include <vector>

static Viewer viewer;

static bool frame_done = false;
static void on_frame_done(void *, wl_callback *cb, uint32_t)
{
    frame_done = true;
    wl_callback_destroy(cb);
}
static const wl_callback_listener frame_listener = {on_frame_done};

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

    // 4. Synchronized mode
    auto frame_of = [&](uint32_t id) {
        return [id](const Msg &x) {
            return x.type == XWM_MSG_FRAME && payload<xwm_frame>(x).surface_id == id;
        };
    };
    auto new_of = [&](uint32_t &id) {
        return [&id](const Msg &x) {
            if (x.type != XWM_MSG_SURFACE_NEW) return false;
            id = payload<xwm_surface_new>(x).surface_id;
            return true;
        };
    };
    wl_surface    *sc  = wl_compositor_create_surface(a.comp);
    wl_subsurface *sss = wl_subcompositor_get_subsurface(a.sub, sc, top);
    wl_surface_attach(sc, make_buffer(&a, 16, 16, 0xffff0000), 0, 0);
    wl_surface_commit(sc);
    uint32_t sc_id = 0;
    CHECK(!viewer_wait(&viewer, &a, new_of(sc_id), 300),
          "a synchronized sub-surface appeared before its parent's commit");
    wl_surface_commit(top);
    CHECK(viewer_wait(&viewer, &a, new_of(sc_id), 2000),
          "no SURFACE_NEW after the parent's commit");
    CHECK(viewer_wait(&viewer, &a, frame_of(sc_id), 2000), "no FRAME after the parent's commit");

    // A new buffer and a frame callback wait for the parent
    wl_surface_attach(sc, make_buffer(&a, 16, 16, 0xff0000ff), 0, 0);
    wl_surface_damage_buffer(sc, 0, 0, 16, 16);
    frame_done = false;
    wl_callback_add_listener(wl_surface_frame(sc), &frame_listener, nullptr);
    wl_surface_commit(sc);
    CHECK(!viewer_wait(&viewer, &a, frame_of(sc_id), 300), "cached FRAME sent early");
    CHECK(!frame_done, "a cached commit's frame callback fired");
    wl_surface_commit(top);
    CHECK(viewer_wait(&viewer, &a, frame_of(sc_id), 2000), "no FRAME with the parent's commit");
    long until = now_ms() + 2000;
    while (!frame_done && now_ms() < until)
        viewer_wait(&viewer, &a, [](const Msg &) { return false; }, 50);
    CHECK(frame_done, "the frame callback didn't fire after the parent's commit");

    // A desynchronized grandchild is still synchronized through its parent
    wl_surface    *gc  = wl_compositor_create_surface(a.comp);
    wl_subsurface *gss = wl_subcompositor_get_subsurface(a.sub, gc, sc);
    wl_subsurface_set_desync(gss);
    wl_surface_attach(gc, make_buffer(&a, 8, 8, 0xff00ff00), 0, 0);
    wl_surface_commit(gc);
    wl_surface_commit(sc);
    uint32_t gc_id = 0;
    CHECK(!viewer_wait(&viewer, &a, new_of(gc_id), 300),
          "a grandchild appeared before the toplevel's commit");
    wl_surface_commit(top);
    CHECK(viewer_wait(&viewer, &a, new_of(gc_id), 2000), "grandchild: no SURFACE_NEW");
    CHECK(viewer_wait(&viewer, &a, frame_of(gc_id), 2000), "grandchild: no FRAME");

    // set_desync: the cache stays until the sub-surface's own commit
    wl_surface_attach(sc, make_buffer(&a, 16, 16, 0xffffff00), 0, 0);
    wl_surface_commit(sc);
    wl_subsurface_set_desync(sss);
    CHECK(!viewer_wait(&viewer, &a, frame_of(sc_id), 300), "set_desync applied the cache");
    wl_surface_commit(sc);
    CHECK(viewer_wait(&viewer, &a, frame_of(sc_id), 2000), "desync commit didn't apply the cache");
    // ...and later commits show at once
    wl_surface_attach(sc, make_buffer(&a, 16, 16, 0xff00ffff), 0, 0);
    wl_surface_commit(sc);
    CHECK(viewer_wait(&viewer, &a, frame_of(sc_id), 2000), "desynchronized commit not shown");

    // 5. A buffer destroyed after attach: pending, then cached
    wl_buffer *gone = make_buffer(&a, 16, 16, 0xff123456);
    wl_surface_attach(sc, gone, 0, 0);
    wl_buffer_destroy(gone);
    wl_surface_commit(sc);
    wl_subsurface_set_sync(sss);
    gone = make_buffer(&a, 16, 16, 0xff654321);
    wl_surface_attach(sc, gone, 0, 0);
    wl_surface_commit(sc);
    wl_buffer_destroy(gone);
    wl_surface_commit(top);
    CHECK(wl_display_roundtrip(a.dpy) >= 0, "the server dropped the app");
    wl_subsurface_destroy(gss);
    wl_subsurface_destroy(sss);

    // 6. Stacking
    Viewer old;
    CHECK(viewer_connect(&old, argv[1], 14), "protocol 14 viewer connect");
    auto stack_of = [&](std::vector<uint32_t> *ids) {
        return [ids, top_id](const Msg &x) {
            if (x.type != XWM_MSG_SURFACE_STACK) return false;
            auto h = payload<xwm_surface_stack>(x);
            if (h.parent_id != top_id) return false;
            ids->assign(h.count, 0);
            if (x.data.size() >= sizeof(h) + h.count * sizeof(uint32_t))
                memcpy(ids->data(), x.data.data() + sizeof(h), h.count * sizeof(uint32_t));
            return true;
        };
    };
    auto ids_str = [](const std::vector<uint32_t> &v) {
        std::string s;
        for (auto i : v) s += std::to_string(i) + " ";
        return s;
    };
    wl_surface    *sa  = wl_compositor_create_surface(a.comp);
    wl_surface    *sb  = wl_compositor_create_surface(a.comp);
    wl_subsurface *ssa = wl_subcompositor_get_subsurface(a.sub, sa, top);
    wl_subsurface *ssb = wl_subcompositor_get_subsurface(a.sub, sb, top);
    wl_surface_attach(sa, make_buffer(&a, 8, 8, 0xff0000ff), 0, 0);
    wl_surface_commit(sa);
    wl_surface_attach(sb, make_buffer(&a, 8, 8, 0xff00ff00), 0, 0);
    wl_surface_commit(sb);
    wl_surface_commit(top);
    uint32_t a_id = 0, b_id = 0;
    CHECK(viewer_wait(&viewer, &a, new_of(a_id), 2000), "stacking: no SURFACE_NEW for A");
    CHECK(viewer_wait(&viewer, &a, new_of(b_id), 2000), "stacking: no SURFACE_NEW for B");
    std::vector<uint32_t> ids;
    CHECK(!viewer_wait(&viewer, &a, stack_of(&ids), 300), "SURFACE_STACK for creation order");

    wl_subsurface_place_above(ssa, sb);
    wl_surface_commit(sa);
    CHECK(!viewer_wait(&viewer, &a, stack_of(&ids), 300),
          "SURFACE_STACK before the parent's commit");
    wl_surface_commit(top);
    CHECK(viewer_wait(&viewer, &a, stack_of(&ids), 2000), "no SURFACE_STACK after place_above");
    CHECK((ids == std::vector<uint32_t>{top_id, b_id, a_id}), "order [%s] (want %u %u %u)",
          ids_str(ids).c_str(), top_id, b_id, a_id);

    wl_subsurface_place_below(ssa, top);
    wl_surface_commit(top);
    CHECK(viewer_wait(&viewer, &a, stack_of(&ids), 2000), "no SURFACE_STACK after place_below");
    CHECK((ids == std::vector<uint32_t>{a_id, top_id, b_id}), "order [%s] (want %u %u %u)",
          ids_str(ids).c_str(), a_id, top_id, b_id);
    wl_subsurface_place_below(ssa, top); // unchanged
    wl_surface_commit(top);
    CHECK(!viewer_wait(&viewer, &a, stack_of(&ids), 300), "SURFACE_STACK for an unchanged order");

    Viewer late;
    CHECK(viewer_connect(&late, argv[1]), "late viewer connect");
    CHECK(viewer_wait(&late, &a, stack_of(&ids), 2000), "late viewer: no SURFACE_STACK");
    CHECK((ids == std::vector<uint32_t>{a_id, top_id, b_id}), "late viewer: order [%s]",
          ids_str(ids).c_str());
    viewer_close(&late);
    // A new sub-surface goes on top at once, and viewers are told
    wl_surface    *sc2  = wl_compositor_create_surface(a.comp);
    wl_subsurface *ssc2 = wl_subcompositor_get_subsurface(a.sub, sc2, top);
    CHECK(viewer_wait(&viewer, &a, stack_of(&ids), 2000), "no SURFACE_STACK for a new sub-surface");
    CHECK(ids.size() == 4 && ids[0] == a_id && ids[1] == top_id && ids[2] == b_id,
          "order with a new sub-surface [%s]", ids_str(ids).c_str());
    wl_subsurface_destroy(ssc2);
    CHECK(!viewer_wait(&old, &a, stack_of(&ids), 300), "protocol 14 viewer got SURFACE_STACK");
    viewer_close(&old);
    wl_subsurface_destroy(ssa);
    wl_subsurface_destroy(ssb);
    app_close(&a);

    // 7. Protocol errors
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
    {
        App e;
        CHECK(app_open(&e), "connect");
        wl_surface    *p1 = wl_compositor_create_surface(e.comp);
        wl_surface    *c1 = wl_compositor_create_surface(e.comp);
        wl_surface    *x  = wl_compositor_create_surface(e.comp);
        wl_subsurface *s1 = wl_subcompositor_get_subsurface(e.sub, c1, p1);
        wl_subsurface_place_above(s1, x);
        expect_error(&e, &wl_subsurface_interface, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                     "place_above an unrelated surface");
        app_close(&e);
    }
    {
        App e;
        CHECK(app_open(&e), "connect");
        wl_surface    *p1 = wl_compositor_create_surface(e.comp);
        wl_surface    *c1 = wl_compositor_create_surface(e.comp);
        wl_subsurface *s1 = wl_subcompositor_get_subsurface(e.sub, c1, p1);
        wl_subsurface_place_below(s1, c1);
        expect_error(&e, &wl_subsurface_interface, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                     "place_below itself");
        app_close(&e);
    }

    viewer_close(&viewer);
    if (failures) return 1;
    printf("test_subsurface: OK\n");
    return 0;
}
