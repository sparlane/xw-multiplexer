/*
 * test_viewporter: wp_viewporter, as an app and a viewer see it.
 *
 * A toplevel with a 128x96 buffer shows its source (16,8 64x48) at 32x24
 * (a factor of 2 in x and y), cropped to its window geometry (4,4 24x16):
 *
 *  1. The viewer gets SURFACE_VIEWPORT after SURFACE_NEW and before the
 *     first FRAME: the geometry's part of the source in buffer pixels
 *     (24,16 48x32) shown at 24x16; the FRAME is the whole buffer at scale 1.
 *  2. Surface damage reaches the viewer as the buffer pixels it covers.
 *  3. The input region is in the image's (logical) coordinates.
 *  4. Pointer coordinates from the viewer are image coordinates (plus the
 *     geometry origin); from a viewer at protocol 15, whole-buffer pixels.
 *  5. A sub-surface's position is relative to the image.
 *  6. A new destination without a buffer sends SURFACE_VIEWPORT, no FRAME.
 *  7. A late viewer gets SURFACE_VIEWPORT before its FRAME; one at protocol
 *     15 never gets one.
 *  8. Destroying the viewport removes it on the next commit (src_w 0).
 *  9. Errors (own connections): a second viewport (viewport_exists), bad
 *     values, a non-integer source without a destination (bad_size), a
 *     source outside the buffer (out_of_buffer), a request after the
 *     surface was destroyed (no_surface).
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_viewporter <viewer-socket-path>
 */
#define TEST_NAME "test_viewporter"
#include "harness.hpp"
#include "../viewporter-client.h"

#include <vector>

static wp_viewporter *vpr = nullptr;
static void           reg_global(void *, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    if (!strcmp(iface, wp_viewporter_interface.name))
        vpr = (wp_viewporter *)wl_registry_bind(r, name, &wp_viewporter_interface, 1);
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static bool bind_viewporter(App *a)
{
    vpr              = nullptr;
    wl_registry *reg = wl_display_get_registry(a->dpy);
    wl_registry_add_listener(reg, &reg_listener, nullptr);
    wl_display_roundtrip(a->dpy);
    return vpr != nullptr;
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
    ptr_x = wl_fixed_to_double(x);
    ptr_y = wl_fixed_to_double(y);
    ptr_events++;
}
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

static void send_ptr(Viewer *v, uint32_t id, xwm_ptr_event type, double x, double y)
{
    xwm_input_ptr p{};
    p.surface_id = id;
    p.event_type = type;
    p.x          = wl_fixed_from_double(x);
    p.y          = wl_fixed_from_double(y);
    viewer_send(v, XWM_MSG_INPUT_PTR, &p, sizeof(p));
}

static bool is_vp(const Msg &m, uint32_t id)
{
    return m.type == XWM_MSG_SURFACE_VIEWPORT && payload<xwm_surface_viewport>(m).surface_id == id;
}

static void expect_error(App *a, uint32_t code, const char *what)
{
    CHECK(app_protocol_error(a, &wp_viewport_interface, code), "%s: expected wp_viewport error %u",
          what, code);
}

static void check_vp(const xwm_surface_viewport &v, double x, double y, double w, double h,
                     int32_t dw, int32_t dh, const char *what)
{
    CHECK(v.src_x == wl_fixed_from_double(x) && v.src_y == wl_fixed_from_double(y) &&
              v.src_w == wl_fixed_from_double(w) && v.src_h == wl_fixed_from_double(h) &&
              v.dst_w == dw && v.dst_h == dh,
          "%s: viewport src %.2f,%.2f %.2fx%.2f dst %dx%d (want %.0f,%.0f %.0fx%.0f dst %dx%d)",
          what, wl_fixed_to_double(v.src_x), wl_fixed_to_double(v.src_y),
          wl_fixed_to_double(v.src_w), wl_fixed_to_double(v.src_h), v.dst_w, v.dst_h, x, y, w, h,
          dw, dh);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    Viewer v;
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");
    Viewer old; // protocol 15: no SURFACE_VIEWPORT
    CHECK(viewer_connect(&old, argv[1], 15), "old viewer connect");

    App a;
    if (!app_open(&a) || !a.seat || !bind_viewporter(&a)) {
        fprintf(stderr, TEST_NAME ": FAIL: can't connect the app, or no wp_viewporter\n");
        return 1;
    }
    wl_pointer *ptr = wl_seat_get_pointer(a.seat);
    wl_pointer_add_listener(ptr, &p_listener, nullptr);

    Toplevel t;
    t.surf = wl_compositor_create_surface(a.comp);
    t.xs   = xdg_wm_base_get_xdg_surface(a.wm, t.surf);
    t.tl   = xdg_surface_get_toplevel(t.xs);
    xdg_surface_add_listener(t.xs, &harness_xs_listener, &t);
    wl_surface_commit(t.surf);
    wl_display_roundtrip(a.dpy);
    CHECK(t.configured_serial, "toplevel configured");
    wp_viewport *vp = wp_viewporter_get_viewport(vpr, t.surf);
    wp_viewport_set_source(vp, wl_fixed_from_int(16), wl_fixed_from_int(8), wl_fixed_from_int(64),
                           wl_fixed_from_int(48));
    wp_viewport_set_destination(vp, 32, 24);
    xdg_surface_set_window_geometry(t.xs, 4, 4, 24, 16);
    wl_surface_attach(t.surf, make_buffer(&a, 128, 96, 0xff336699), 0, 0);
    wl_surface_commit(t.surf);

    // 1. SURFACE_NEW, SURFACE_VIEWPORT, then the whole buffer
    Msg m;
    CHECK(viewer_wait_type(&v, &a, XWM_MSG_SURFACE_NEW, 2000, &m), "no SURFACE_NEW");
    const uint32_t id      = payload<xwm_surface_new>(m).surface_id;
    bool           vp_seen = false, frame_seen = false, order_ok = true;
    viewer_wait(
        &v, &a,
        [&](const Msg &x) {
            if (is_vp(x, id)) {
                vp_seen = true;
                check_vp(payload<xwm_surface_viewport>(x), 24, 16, 48, 32, 24, 16, "first");
            } else if (x.type == XWM_MSG_FRAME && payload<xwm_frame>(x).surface_id == id) {
                if (!vp_seen) order_ok = false;
                frame_seen = true;
                auto f     = payload<xwm_frame>(x);
                CHECK(f.width == 128 && f.height == 96 && f.buffer_scale == 1,
                      "FRAME %ux%u scale %u (want the whole 128x96 buffer at 1)", f.width, f.height,
                      f.buffer_scale);
            }
            return frame_seen;
        },
        2000);
    CHECK(vp_seen && frame_seen && order_ok, "SURFACE_VIEWPORT %d then FRAME %d (in order %d)",
          vp_seen, frame_seen, order_ok);
    CHECK(!viewer_wait(
              &old, &a, [&](const Msg &x) { return is_vp(x, id); }, 300),
          "a protocol 15 viewer got SURFACE_VIEWPORT");

    // 2. Surface damage (2,2 3x3) → pixels 16+2*2=20.. 8+2*2=12.., 6x6
    wl_surface_attach(t.surf, make_buffer(&a, 128, 96, 0xff112233), 0, 0);
    wl_surface_damage(t.surf, 2, 2, 3, 3);
    wl_surface_commit(t.surf);
    CHECK(viewer_wait(
              &v, &a,
              [&](const Msg &x) {
                  return x.type == XWM_MSG_FRAME && payload<xwm_frame>(x).surface_id == id;
              },
              2000, &m),
          "no FRAME for the damage");
    {
        auto f = payload<xwm_frame>(m);
        CHECK(f.num_rects == 1, "%u damage rects (want 1)", f.num_rects);
        if (f.num_rects == 1 && m.data.size() >= sizeof(f) + sizeof(xwm_rect)) {
            xwm_rect r;
            memcpy(&r, m.data.data() + sizeof(f), sizeof(r));
            CHECK(r.x == 20 && r.y == 12 && r.w == 6 && r.h == 6,
                  "damage rect %u,%u %ux%u (want 20,12 6x6)", r.x, r.y, r.w, r.h);
        }
    }

    // 3. Input region (6,6)-(16,16) in surface units → image (2,2 10x10)
    wl_region *reg = wl_compositor_create_region(a.comp);
    wl_region_add(reg, 6, 6, 10, 10);
    wl_surface_set_input_region(t.surf, reg);
    wl_region_destroy(reg);
    wl_surface_commit(t.surf);
    CHECK(viewer_wait(
              &v, &a,
              [&](const Msg &x) {
                  return x.type == XWM_MSG_SURFACE_INPUT_REGION &&
                         payload<xwm_surface_input_region>(x).surface_id == id;
              },
              2000, &m),
          "no SURFACE_INPUT_REGION");
    {
        auto h = payload<xwm_surface_input_region>(m);
        CHECK(h.num_rects == 1 && m.data.size() >= sizeof(h) + sizeof(xwm_region_rect),
              "%u input rects", h.num_rects);
        if (h.num_rects == 1 && m.data.size() >= sizeof(h) + sizeof(xwm_region_rect)) {
            xwm_region_rect r;
            memcpy(&r, m.data.data() + sizeof(h), sizeof(r));
            CHECK(r.x == 2 && r.y == 2 && r.w == 10 && r.h == 10,
                  "input rect %d,%d %dx%d (want 2,2 10x10)", r.x, r.y, r.w, r.h);
        }
    }

    // 4. Pointer: image (5,6) → surface (9,10); from the old viewer, buffer
    //    pixel (40,20) → surface ((40-16)/2, (20-8)/2) = (12,6)
    send_ptr(&v, id, XWM_PTR_ENTER, 5, 6);
    ptr_events = 0;
    viewer_wait(&v, &a, [](const Msg &) { return ptr_events > 0; }, 2000);
    CHECK(ptr_x == 9 && ptr_y == 10, "enter at %.2f,%.2f (want 9,10)", ptr_x, ptr_y);
    ptr_events = 0;
    send_ptr(&old, id, XWM_PTR_ENTER, 40, 20); // claims primary
    viewer_wait(&old, &a, [](const Msg &) { return ptr_events > 0; }, 2000);
    CHECK(ptr_x == 12 && ptr_y == 6, "old viewer's enter at %.2f,%.2f (want 12,6)", ptr_x, ptr_y);
    send_ptr(&v, id, XWM_PTR_ENTER, 5, 6); // primary back

    // 5. A sub-surface at surface (3,3): image (-1,-1)
    wl_surface    *cs  = wl_compositor_create_surface(a.comp);
    wl_subsurface *css = wl_subcompositor_get_subsurface(a.sub, cs, t.surf);
    wl_subsurface_set_position(css, 3, 3);
    wl_surface_attach(cs, make_buffer(&a, 4, 4, 0xffffffff), 0, 0);
    wl_surface_commit(cs);
    wl_surface_commit(t.surf);
    CHECK(viewer_wait(
              &v, &a,
              [&](const Msg &x) {
                  return x.type == XWM_MSG_SURFACE_NEW &&
                         payload<xwm_surface_new>(x).parent_id == id;
              },
              2000, &m),
          "no SURFACE_NEW for the sub-surface");
    {
        auto sn = payload<xwm_surface_new>(m);
        CHECK(sn.popup_x == -1 && sn.popup_y == -1, "sub-surface at %d,%d (want -1,-1)", sn.popup_x,
              sn.popup_y);
    }
    wl_subsurface_destroy(css);
    wl_surface_destroy(cs);

    // 6. A new destination without a buffer: 64x48 (factor 1), no FRAME
    wp_viewport_set_destination(vp, 64, 48);
    wl_surface_commit(t.surf);
    bool frame = false;
    CHECK(viewer_wait(
              &v, &a,
              [&](const Msg &x) {
                  if (x.type == XWM_MSG_FRAME && payload<xwm_frame>(x).surface_id == id)
                      frame = true;
                  return is_vp(x, id);
              },
              2000, &m),
          "no SURFACE_VIEWPORT for a new destination");
    check_vp(payload<xwm_surface_viewport>(m), 20, 12, 24, 16, 24, 16, "new destination");
    CHECK(!frame && !viewer_wait(
                        &v, &a,
                        [&](const Msg &x) {
                            return x.type == XWM_MSG_FRAME &&
                                   payload<xwm_frame>(x).surface_id == id;
                        },
                        300),
          "a FRAME for a viewport change without a buffer");

    // 7. A late viewer: SURFACE_NEW, SURFACE_VIEWPORT, FRAME
    {
        Viewer late;
        CHECK(viewer_connect(&late, argv[1]), "late viewer connect");
        bool late_vp = false, late_frame = false, late_order = true;
        viewer_wait(
            &late, &a,
            [&](const Msg &x) {
                if (is_vp(x, id)) late_vp = true;
                if (x.type == XWM_MSG_FRAME && payload<xwm_frame>(x).surface_id == id) {
                    if (!late_vp) late_order = false;
                    late_frame = true;
                }
                return late_frame;
            },
            2000);
        CHECK(late_vp && late_frame && late_order, "late viewer: viewport %d frame %d order %d",
              late_vp, late_frame, late_order);
        viewer_close(&late);
    }

    // 8. Destroying the viewport: gone on the next commit
    wp_viewport_destroy(vp);
    wl_surface_commit(t.surf);
    CHECK(viewer_wait(
              &v, &a, [&](const Msg &x) { return is_vp(x, id); }, 2000, &m),
          "no SURFACE_VIEWPORT when the viewport went");
    CHECK(payload<xwm_surface_viewport>(m).src_w == 0, "the viewport wasn't removed");
    app_close(&a);

    // 9. Errors
    {
        App e;
        CHECK(app_open(&e) && bind_viewporter(&e), "connect");
        wl_surface *s = wl_compositor_create_surface(e.comp);
        wp_viewporter_get_viewport(vpr, s);
        wp_viewporter_get_viewport(vpr, s);
        CHECK(app_protocol_error(&e, &wp_viewporter_interface, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS),
              "a second viewport: expected viewport_exists");
        app_close(&e);
    }
    {
        App e;
        CHECK(app_open(&e) && bind_viewporter(&e), "connect");
        wp_viewport *p = wp_viewporter_get_viewport(vpr, wl_compositor_create_surface(e.comp));
        wp_viewport_set_source(p, wl_fixed_from_int(-2), 0, wl_fixed_from_int(4),
                               wl_fixed_from_int(4));
        expect_error(&e, WP_VIEWPORT_ERROR_BAD_VALUE, "negative source x");
        app_close(&e);
    }
    {
        App e;
        CHECK(app_open(&e) && bind_viewporter(&e), "connect");
        wp_viewport *p = wp_viewporter_get_viewport(vpr, wl_compositor_create_surface(e.comp));
        wp_viewport_set_destination(p, 0, 4);
        expect_error(&e, WP_VIEWPORT_ERROR_BAD_VALUE, "zero destination width");
        app_close(&e);
    }
    {
        App e;
        CHECK(app_open(&e) && bind_viewporter(&e), "connect");
        wl_surface  *s = wl_compositor_create_surface(e.comp);
        wp_viewport *p = wp_viewporter_get_viewport(vpr, s);
        wp_viewport_set_source(p, 0, 0, wl_fixed_from_double(10.5), wl_fixed_from_int(4));
        wl_surface_attach(s, make_buffer(&e, 16, 16, 0xff000000), 0, 0);
        wl_surface_commit(s);
        expect_error(&e, WP_VIEWPORT_ERROR_BAD_SIZE, "non-integer source, no destination");
        app_close(&e);
    }
    {
        App e;
        CHECK(app_open(&e) && bind_viewporter(&e), "connect");
        wl_surface  *s = wl_compositor_create_surface(e.comp);
        wp_viewport *p = wp_viewporter_get_viewport(vpr, s);
        wp_viewport_set_source(p, wl_fixed_from_int(8), 0, wl_fixed_from_int(10),
                               wl_fixed_from_int(4));
        wl_surface_attach(s, make_buffer(&e, 16, 16, 0xff000000), 0, 0);
        wl_surface_commit(s);
        expect_error(&e, WP_VIEWPORT_ERROR_OUT_OF_BUFFER, "source outside the buffer");
        app_close(&e);
    }
    {
        App e;
        CHECK(app_open(&e) && bind_viewporter(&e), "connect");
        wl_surface  *s = wl_compositor_create_surface(e.comp);
        wp_viewport *p = wp_viewporter_get_viewport(vpr, s);
        wl_surface_destroy(s);
        wp_viewport_set_destination(p, 4, 4);
        expect_error(&e, WP_VIEWPORT_ERROR_NO_SURFACE, "after the surface was destroyed");
        app_close(&e);
    }

    viewer_close(&old);
    viewer_close(&v);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
