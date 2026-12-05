/*
 * test_scroll: an XWM_PTR_SCROLL frame reaches the app as one wl_pointer
 * frame, with what each wl_pointer's version can carry.
 *
 * The app has three wl_pointers, from seats bound at versions 9, 5 and 4:
 *
 *  1. A wheel scroll (source, value120, direction, a stop on the other
 *     axis): v9 gets axis_source, axis_relative_direction, axis_value120,
 *     axis, axis_stop, frame; v5 gets axis_discrete instead of value120 and
 *     no direction; v4 (no frames) gets just the axis.
 *  2. A legacy XWM_PTR_AXIS still gets axis + frame.
 *  3. A wheel-tilt source isn't sent to a v5 pointer (it is new in v6).
 *  4. A SCROLL too short to hold its scroll data is ignored.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_scroll <viewer-socket-path>
 */
#define TEST_NAME "test_scroll"
#include "harness.hpp"

#include <string>

struct Ptr {
    wl_pointer              *p = nullptr;
    std::vector<std::string> ev;
};

static std::string fx(wl_fixed_t v) { return std::to_string(wl_fixed_to_double(v)); }

static void p_enter(void *, wl_pointer *, uint32_t, wl_surface *, wl_fixed_t, wl_fixed_t) {}
static void p_leave(void *, wl_pointer *, uint32_t, wl_surface *) {}
static void p_motion(void *, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t) {}
static void p_button(void *, wl_pointer *, uint32_t, uint32_t, uint32_t, uint32_t) {}
static void p_axis(void *d, wl_pointer *, uint32_t, uint32_t axis, wl_fixed_t v)
{
    ((Ptr *)d)->ev.push_back("axis " + std::to_string(axis) + " " + fx(v));
}
static void p_frame(void *d, wl_pointer *) { ((Ptr *)d)->ev.emplace_back("frame"); }
static void p_source(void *d, wl_pointer *, uint32_t s)
{
    ((Ptr *)d)->ev.push_back("source " + std::to_string(s));
}
static void p_stop(void *d, wl_pointer *, uint32_t, uint32_t axis)
{
    ((Ptr *)d)->ev.push_back("stop " + std::to_string(axis));
}
static void p_discrete(void *d, wl_pointer *, uint32_t axis, int32_t n)
{
    ((Ptr *)d)->ev.push_back("discrete " + std::to_string(axis) + " " + std::to_string(n));
}
static void p_v120(void *d, wl_pointer *, uint32_t axis, int32_t n)
{
    ((Ptr *)d)->ev.push_back("v120 " + std::to_string(axis) + " " + std::to_string(n));
}
static void p_dir(void *d, wl_pointer *, uint32_t axis, uint32_t dir)
{
    ((Ptr *)d)->ev.push_back("dir " + std::to_string(axis) + " " + std::to_string(dir));
}
static const wl_pointer_listener ptr_listener = {p_enter,    p_leave, p_motion, p_button,
                                                 p_axis,     p_frame, p_source, p_stop,
                                                 p_discrete, p_v120,  p_dir};

static uint32_t seat_name = 0;
static void     reg_global(void *, wl_registry *, uint32_t name, const char *iface, uint32_t)
{
    if (!strcmp(iface, wl_seat_interface.name)) seat_name = name;
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static std::string joined(const std::vector<std::string> &v)
{
    std::string s;
    for (const auto &e : v) s += (s.empty() ? "" : ", ") + e;
    return s;
}

static void send_scroll(Viewer *v, uint32_t surface, const xwm_ptr_scroll &s, size_t len)
{
    uint8_t       buf[sizeof(xwm_input_ptr) + sizeof(xwm_ptr_scroll)];
    xwm_input_ptr p{};
    p.surface_id = surface;
    p.event_type = XWM_PTR_SCROLL;
    p.time_ms    = 1234;
    memcpy(buf, &p, sizeof(p));
    memcpy(buf + sizeof(p), &s, sizeof(s));
    viewer_send(v, XWM_MSG_INPUT_PTR, buf, (uint32_t)len);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    Viewer v;
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");
    App a;
    if (!app_open(&a)) {
        fprintf(stderr, TEST_NAME ": can't connect the app\n");
        return 1;
    }
    wl_registry *reg = wl_display_get_registry(a.dpy);
    wl_registry_add_listener(reg, &reg_listener, nullptr);
    wl_display_roundtrip(a.dpy);
    CHECK(seat_name, "no wl_seat");

    const uint32_t versions[3] = {9, 5, 4};
    Ptr            ptrs[3];
    for (int i = 0; i < 3; ++i) {
        auto *seat = (wl_seat *)wl_registry_bind(reg, seat_name, &wl_seat_interface, versions[i]);
        ptrs[i].p  = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(ptrs[i].p, &ptr_listener, &ptrs[i]);
    }

    Toplevel t;
    CHECK(map_toplevel(&a, &t, 64, 64, "scroll"), "toplevel");
    Msg m;
    CHECK(viewer_wait_type(&v, &a, XWM_MSG_SURFACE_NEW, 2000, &m), "SURFACE_NEW");
    const uint32_t sid = payload<xwm_surface_new>(m).surface_id;

    xwm_input_ptr enter{};
    enter.surface_id = sid;
    enter.event_type = XWM_PTR_ENTER;
    enter.x          = wl_fixed_from_int(10);
    enter.y          = wl_fixed_from_int(10);
    viewer_send(&v, XWM_MSG_INPUT_PTR, &enter, sizeof(enter));
    wl_display_roundtrip(a.dpy);
    for (auto &p : ptrs) p.ev.clear();

    // 1. A full wheel frame
    xwm_ptr_scroll s{};
    s.flags = XWM_SCROLL_HAS_SOURCE | (XWM_SCROLL_VALUE << 0) | (XWM_SCROLL_VALUE120 << 0) |
              (XWM_SCROLL_DIRECTION << 0) | (XWM_SCROLL_STOP << 1);
    s.source       = WL_POINTER_AXIS_SOURCE_WHEEL;
    s.value[0]     = wl_fixed_from_int(30);
    s.value120[0]  = 240;
    s.direction[0] = WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED;
    send_scroll(&v, sid, s, sizeof(xwm_input_ptr) + sizeof(s));
    wl_display_roundtrip(a.dpy);
    const std::string want9 = "source 0, dir 0 1, v120 0 240, axis 0 30.000000, stop 1, frame";
    const std::string want5 = "source 0, discrete 0 2, axis 0 30.000000, stop 1, frame";
    const std::string want4 = "axis 0 30.000000";
    CHECK(joined(ptrs[0].ev) == want9, "v9 got [%s], want [%s]", joined(ptrs[0].ev).c_str(),
          want9.c_str());
    CHECK(joined(ptrs[1].ev) == want5, "v5 got [%s], want [%s]", joined(ptrs[1].ev).c_str(),
          want5.c_str());
    CHECK(joined(ptrs[2].ev) == want4, "v4 got [%s], want [%s]", joined(ptrs[2].ev).c_str(),
          want4.c_str());
    for (auto &p : ptrs) p.ev.clear();

    // 2. Legacy single axis event
    xwm_input_ptr ax{};
    ax.surface_id = sid;
    ax.event_type = XWM_PTR_AXIS;
    ax.button     = WL_POINTER_AXIS_HORIZONTAL_SCROLL;
    ax.x          = wl_fixed_from_int(-5);
    viewer_send(&v, XWM_MSG_INPUT_PTR, &ax, sizeof(ax));
    wl_display_roundtrip(a.dpy);
    CHECK(joined(ptrs[0].ev) == "axis 1 -5.000000, frame", "legacy axis: v9 got [%s]",
          joined(ptrs[0].ev).c_str());
    for (auto &p : ptrs) p.ev.clear();

    // 3. Tilt: not a v5 source
    s          = {};
    s.flags    = XWM_SCROLL_HAS_SOURCE | (XWM_SCROLL_VALUE << 1);
    s.source   = WL_POINTER_AXIS_SOURCE_WHEEL_TILT;
    s.value[1] = wl_fixed_from_int(15);
    send_scroll(&v, sid, s, sizeof(xwm_input_ptr) + sizeof(s));
    wl_display_roundtrip(a.dpy);
    CHECK(joined(ptrs[0].ev) == "source 3, axis 1 15.000000, frame", "tilt: v9 got [%s]",
          joined(ptrs[0].ev).c_str());
    CHECK(joined(ptrs[1].ev) == "axis 1 15.000000, frame", "tilt: v5 got [%s]",
          joined(ptrs[1].ev).c_str());
    for (auto &p : ptrs) p.ev.clear();

    // 4. Truncated
    send_scroll(&v, sid, s, sizeof(xwm_input_ptr) + 4);
    wl_display_roundtrip(a.dpy);
    CHECK(ptrs[0].ev.empty(), "truncated SCROLL delivered [%s]", joined(ptrs[0].ev).c_str());

    app_close(&a);
    viewer_close(&v);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
