/*
 * test_cursor_shape: wp_cursor_shape_v1 shapes reach viewers.
 *
 *  1. set_shape before the pointer entered the app, or with a serial that
 *     isn't the latest enter's, is ignored.
 *  2. With the enter's serial, viewers at protocol 13 get CURSOR_SHAPE with
 *     the shape; a viewer at 12 gets nothing.
 *  3. A viewer attaching later gets the current shape.
 *  4. wl_pointer.set_cursor with no surface replaces the shape: viewers get
 *     a CURSOR with no image (hidden), and a late viewer no shape.
 *  5. A cursor surface replaces a shape, and a shape a cursor surface: the
 *     surface's later commits send no CURSOR.
 *  6. A device whose wl_pointer was destroyed is inert.
 *  7. Shape 0 and shapes past version 1's last (zoom_out) are
 *     invalid_shape errors.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_cursor_shape <viewer-socket-path>
 */
#define TEST_NAME "test_cursor_shape"
#include "harness.hpp"
#include "../cursor-shape-v1-client.h"

static wp_cursor_shape_manager_v1 *mgr = nullptr;
static void reg_global(void *, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name))
        mgr = (wp_cursor_shape_manager_v1 *)wl_registry_bind(
            r, name, &wp_cursor_shape_manager_v1_interface, 1);
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static uint32_t enter_serial = 0;
static int      enters       = 0;
static void     p_enter(void *, wl_pointer *, uint32_t serial, wl_surface *, wl_fixed_t, wl_fixed_t)
{
    enter_serial = serial;
    enters++;
}
static void p_leave(void *, wl_pointer *, uint32_t, wl_surface *) {}
static void p_motion(void *, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t) {}
static void p_button(void *, wl_pointer *, uint32_t, uint32_t, uint32_t, uint32_t) {}
static void p_axis(void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {}
static void p_frame(void *, wl_pointer *) {}
static void p_axis_source(void *, wl_pointer *, uint32_t) {}
static void p_axis_stop(void *, wl_pointer *, uint32_t, uint32_t) {}
static void p_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) {}
static void p_axis_value120(void *, wl_pointer *, uint32_t, int32_t) {}
static void p_axis_rel(void *, wl_pointer *, uint32_t, uint32_t) {}
static const wl_pointer_listener p_listener = {
    p_enter,       p_leave,     p_motion,        p_button,        p_axis,     p_frame,
    p_axis_source, p_axis_stop, p_axis_discrete, p_axis_value120, p_axis_rel,
};

// A viewer attached at protocol `version`.
static bool viewer_connect_at(Viewer *v, const char *path, uint32_t version)
{
    v->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(v->fd, (sockaddr *)&addr, sizeof(addr)) < 0) return false;
    if (!viewer_wait_type(v, nullptr, XWM_MSG_HELLO, 2000)) return false;
    xwm_attach_ack ack{version};
    return viewer_send(v, XWM_MSG_ATTACH_ACK, &ack, sizeof(ack));
}

static bool is_cursor_msg(const Msg &m)
{
    return m.type == XWM_MSG_CURSOR || m.type == XWM_MSG_CURSOR_SHAPE;
}

// The next CURSOR or CURSOR_SHAPE within ms (false: none).
static bool next_cursor(Viewer *v, App *a, Msg *m, int ms)
{
    return viewer_wait(v, a, is_cursor_msg, ms, m);
}

static uint32_t shape_of(const Msg &m)
{
    return m.type == XWM_MSG_CURSOR_SHAPE ? payload<xwm_cursor_shape>(m).shape : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    Viewer v; // primary, at the newest version
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");
    Viewer old; // at 12: no CURSOR_SHAPE
    CHECK(viewer_connect_at(&old, argv[1], 12), "old viewer connect");

    App a;
    if (!app_open(&a) || !a.seat) {
        fprintf(stderr, TEST_NAME ": can't connect the app\n");
        return 1;
    }
    wl_registry *reg = wl_display_get_registry(a.dpy);
    wl_registry_add_listener(reg, &reg_listener, nullptr);
    wl_display_roundtrip(a.dpy);
    if (!mgr) {
        fprintf(stderr, TEST_NAME ": FAIL: no wp_cursor_shape_manager_v1 global\n");
        return 1;
    }
    wl_pointer *ptr = wl_seat_get_pointer(a.seat);
    wl_pointer_add_listener(ptr, &p_listener, nullptr);
    wp_cursor_shape_device_v1 *dev = wp_cursor_shape_manager_v1_get_pointer(mgr, ptr);

    Toplevel t;
    CHECK(map_toplevel(&a, &t, 64, 64, "cursor-shape"), "toplevel");
    Msg m;
    CHECK(viewer_wait_type(&v, &a, XWM_MSG_SURFACE_NEW, 2000, &m), "no SURFACE_NEW");
    const uint32_t sid = payload<xwm_surface_new>(m).surface_id;
    CHECK(viewer_wait_type(&v, &a, XWM_MSG_FRAME, 2000), "no FRAME");

    // 1. Before the pointer entered: ignored
    wp_cursor_shape_device_v1_set_shape(dev, 0, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
    wl_display_roundtrip(a.dpy);
    CHECK(!next_cursor(&v, &a, &m, 300), "step 1: shape before enter sent (type 0x%x)", m.type);

    xwm_input_ptr pe{};
    pe.surface_id = sid;
    pe.event_type = XWM_PTR_ENTER;
    pe.x = pe.y = wl_fixed_from_int(5);
    viewer_send(&v, XWM_MSG_INPUT_PTR, &pe, sizeof(pe));
    long deadline = now_ms() + 2000;
    while (!enters && now_ms() < deadline) {
        wl_display_roundtrip(a.dpy);
        usleep(10000);
    }
    CHECK(enters > 0, "no pointer enter");

    wp_cursor_shape_device_v1_set_shape(dev, enter_serial + 1000,
                                        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
    wl_display_roundtrip(a.dpy);
    CHECK(!next_cursor(&v, &a, &m, 300), "step 1: shape with a wrong serial sent");

    // 2.
    wp_cursor_shape_device_v1_set_shape(dev, enter_serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
    wl_display_flush(a.dpy);
    CHECK(next_cursor(&v, &a, &m, 2000) && shape_of(m) == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT,
          "step 2: no CURSOR_SHAPE text (type 0x%x shape %u)", m.type, shape_of(m));
    CHECK(!next_cursor(&old, &a, &m, 300), "step 2: a viewer at 12 got type 0x%x", m.type);

    // 3.
    wp_cursor_shape_device_v1_set_shape(dev, enter_serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
    wl_display_flush(a.dpy);
    CHECK(next_cursor(&v, &a, &m, 2000) && shape_of(m) == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER,
          "step 3: no CURSOR_SHAPE pointer");
    {
        Viewer late;
        CHECK(viewer_connect(&late, argv[1]), "late viewer connect");
        CHECK(next_cursor(&late, &a, &m, 2000) &&
                  shape_of(m) == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER,
              "step 3: late viewer didn't get the shape (type 0x%x)", m.type);
        viewer_close(&late);
    }

    // 4. Hidden
    wl_pointer_set_cursor(ptr, enter_serial, nullptr, 0, 0);
    wl_display_flush(a.dpy);
    CHECK(next_cursor(&v, &a, &m, 2000) && m.type == XWM_MSG_CURSOR &&
              payload<xwm_cursor>(m).width == 0,
          "step 4: no hidden CURSOR (type 0x%x)", m.type);
    CHECK(next_cursor(&old, &a, &m, 2000) && m.type == XWM_MSG_CURSOR &&
              payload<xwm_cursor>(m).width == 0,
          "step 4: the viewer at 12 got no hidden CURSOR");
    {
        Viewer late;
        CHECK(viewer_connect(&late, argv[1]), "late viewer connect");
        CHECK(!next_cursor(&late, &a, &m, 300), "step 4: late viewer got type 0x%x", m.type);
        viewer_close(&late);
    }

    // 5. A cursor surface, then a shape: the surface stops being the cursor
    wl_surface *cs = wl_compositor_create_surface(a.comp);
    wl_pointer_set_cursor(ptr, enter_serial, cs, 1, 2);
    wl_surface_attach(cs, make_buffer(&a, 16, 16, 0xff00ff00), 0, 0);
    wl_surface_damage_buffer(cs, 0, 0, 16, 16);
    wl_surface_commit(cs);
    wl_display_flush(a.dpy);
    CHECK(next_cursor(&v, &a, &m, 2000) && m.type == XWM_MSG_CURSOR &&
              payload<xwm_cursor>(m).width == 16,
          "step 5: no 16x16 CURSOR (type 0x%x)", m.type);
    wp_cursor_shape_device_v1_set_shape(dev, enter_serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT);
    wl_display_flush(a.dpy);
    CHECK(next_cursor(&v, &a, &m, 2000) && shape_of(m) == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT,
          "step 5: no CURSOR_SHAPE wait");
    wl_surface_attach(cs, make_buffer(&a, 16, 16, 0xffff0000), 0, 0);
    wl_surface_damage_buffer(cs, 0, 0, 16, 16);
    wl_surface_commit(cs);
    wl_display_flush(a.dpy);
    CHECK(!next_cursor(&v, &a, &m, 300), "step 5: old cursor surface's commit sent 0x%x", m.type);

    // 6. The device's wl_pointer is destroyed
    wl_pointer_release(ptr);
    wp_cursor_shape_device_v1_set_shape(dev, enter_serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP);
    wl_display_roundtrip(a.dpy);
    CHECK(wl_display_get_error(a.dpy) == 0, "step 6: inert device caused an error");
    CHECK(!next_cursor(&v, &a, &m, 300), "step 6: inert device sent 0x%x", m.type);
    wp_cursor_shape_device_v1_destroy(dev);
    app_close(&a);

    // 7. Invalid shapes, each on its own connection
    for (uint32_t bad : {0u, XWM_CURSOR_SHAPE_MAX + 1}) {
        App b;
        CHECK(app_open(&b) && b.seat, "step 7: app");
        mgr            = nullptr;
        wl_registry *r = wl_display_get_registry(b.dpy);
        wl_registry_add_listener(r, &reg_listener, nullptr);
        wl_display_roundtrip(b.dpy);
        wl_pointer                *p = wl_seat_get_pointer(b.seat);
        wp_cursor_shape_device_v1 *d = wp_cursor_shape_manager_v1_get_pointer(mgr, p);
        wp_cursor_shape_device_v1_set_shape(d, 0, bad);
        CHECK(app_protocol_error(&b, &wp_cursor_shape_device_v1_interface,
                                 WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE),
              "step 7: shape %u not an invalid_shape error", bad);
        app_close(&b);
    }

    viewer_close(&old);
    viewer_close(&v);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
