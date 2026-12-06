/*
 * test_ping: the server pings apps and tells viewers which don't answer.
 *
 * Runs against a server with a short XWM_PING_INTERVAL_MS.
 *
 *  1. App A maps a toplevel and ignores pings: viewers get
 *     SURFACE_RESPONSIVE(responsive=0) for it, and a viewer attaching later
 *     gets it right after SURFACE_NEW.
 *  2. App B answers pings: nothing is ever said about its toplevel.
 *  3. A pong with a serial that wasn't sent changes nothing; answering the
 *     ping that is out makes A responsive again (SURFACE_RESPONSIVE 1).
 *  4. A is not disconnected meanwhile.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_ping <viewer-socket-path>
 */
#define TEST_NAME "test_ping"
#include "harness.hpp"

static bool is_responsive_msg(const Msg &m, uint32_t id, uint32_t responsive)
{
    if (m.type != XWM_MSG_SURFACE_RESPONSIVE) return false;
    auto r = payload<xwm_surface_responsive>(m);
    return r.surface_id == id && r.responsive == responsive;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    Viewer v;
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");

    App a, b;
    if (!app_open(&a) || !app_open(&b)) {
        fprintf(stderr, TEST_NAME ": can't connect the apps\n");
        return 1;
    }
    a.answer_pings = false;
    Toplevel ta, tb;
    Msg      m;
    CHECK(map_toplevel(&a, &ta, 40, 40, "stuck"), "A's toplevel");
    CHECK(viewer_wait_type(&v, &a, XWM_MSG_SURFACE_NEW, 2000, &m), "A's SURFACE_NEW");
    const uint32_t id_a = payload<xwm_surface_new>(m).surface_id;
    CHECK(map_toplevel(&b, &tb, 40, 40, "fine"), "B's toplevel");
    CHECK(viewer_wait_type(&v, &b, XWM_MSG_SURFACE_NEW, 2000, &m), "B's SURFACE_NEW");
    const uint32_t id_b = payload<xwm_surface_new>(m).surface_id;

    // 1 + 2: A is reported, B never.  Both apps' events are dispatched (A
    // sees the pings but doesn't answer; B's roundtrip each step answers).
    bool b_reported = false, a_stuck = false;
    long until   = now_ms() + 5000;
    long b_until = 0; // after A is flagged, watch B a little longer
    while (now_ms() < (b_until ? b_until : until)) {
        Msg x;
        wl_display_roundtrip(b.dpy);
        if (!viewer_next(&v, &a, &x, 20)) continue;
        if (x.type == XWM_MSG_SURFACE_RESPONSIVE &&
            payload<xwm_surface_responsive>(x).surface_id == id_b)
            b_reported = true;
        if (!a_stuck && is_responsive_msg(x, id_a, 0)) {
            a_stuck = true;
            b_until = now_ms() + 900; // three ping intervals
        }
    }
    CHECK(a_stuck, "SURFACE_RESPONSIVE(0) for the app that ignores pings");
    CHECK(a.pings >= 1, "A got %d pings", a.pings);
    CHECK(!b_reported, "the app answering pings was reported");
    CHECK(b.pings >= 2, "B got %d pings", b.pings);

    // A late viewer learns it with the surface
    Viewer late;
    CHECK(viewer_connect(&late, argv[1]), "late viewer connect");
    bool seen_new = false;
    CHECK(viewer_wait(
              &late, &a,
              [&](const Msg &x) {
                  if (x.type == XWM_MSG_SURFACE_NEW &&
                      payload<xwm_surface_new>(x).surface_id == id_a)
                      seen_new = true;
                  return seen_new && is_responsive_msg(x, id_a, 0);
              },
              2000),
          "late viewer: SURFACE_RESPONSIVE(0) after SURFACE_NEW");

    // 3. A made-up serial doesn't count; the real one does
    xdg_wm_base_pong(a.wm, a.last_ping + 1000);
    CHECK(!viewer_wait(
              &v, &a, [&](const Msg &x) { return is_responsive_msg(x, id_a, 1); }, 300),
          "a pong with a serial never sent made A responsive");
    a.answer_pings = true;
    xdg_wm_base_pong(a.wm, a.last_ping);
    CHECK(viewer_wait(
              &v, &a, [&](const Msg &x) { return is_responsive_msg(x, id_a, 1); }, 2000),
          "SURFACE_RESPONSIVE(1) once A answers");
    CHECK(viewer_wait(
              &late, &a, [&](const Msg &x) { return is_responsive_msg(x, id_a, 1); }, 2000),
          "late viewer: SURFACE_RESPONSIVE(1)");

    // 4. Still connected
    CHECK(wl_display_roundtrip(a.dpy) >= 0, "A disconnected");

    app_close(&a);
    app_close(&b);
    viewer_close(&late);
    viewer_close(&v);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
