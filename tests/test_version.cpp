/*
 * test_version: protocol version negotiation and unknown messages.
 *
 *  1. HELLO carries the server's newest and oldest versions.
 *  2. A viewer whose newest version is older than the server's oldest is
 *     closed after its ATTACH_ACK.
 *  3. A viewer newer than the server is accepted (they use the server's
 *     newest version) and gets the session as usual.
 *  4. A message type the server doesn't know is skipped: the connection
 *     stays up and later messages are still handled.
 *  5. xwm_agree_version picks the lower newest version, or none.
 *  6. Before ATTACH_ACK a viewer gets nothing but HELLO (no session state,
 *     no frames) and its input is ignored; the state follows its ACK.
 *  7. FRAMEs are zstd-compressed for a viewer at version 12, zlib for one
 *     at 11.
 *  8. SURFACE_CONFIGURE from a viewer at 18 carries a set of states: the
 *     app gets each of them its xdg_toplevel version has (activated and
 *     resizing together, not their numbers ORed); from a viewer at 17 the
 *     state is a single xdg_toplevel state.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_version <viewer-socket-path>
 */
#define TEST_NAME "test_version"
#include "harness.hpp"

static int  keys = 0;
static void kb_keymap(void *, wl_keyboard *, uint32_t, int fd, uint32_t) { close(fd); }
static void kb_enter(void *, wl_keyboard *, uint32_t, wl_surface *, wl_array *) {}
static void kb_leave(void *, wl_keyboard *, uint32_t, wl_surface *) {}
static void kb_key(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t) { keys++; }
static void kb_mods(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
static void kb_repeat(void *, wl_keyboard *, int32_t, int32_t) {}
static const wl_keyboard_listener kb_listener = {kb_keymap, kb_enter, kb_leave,
                                                 kb_key,    kb_mods,  kb_repeat};

// The toplevel's latest configure.
struct Cfg {
    int                   count = 0;
    int32_t               w = -1, h = -1;
    std::vector<uint32_t> states;
};
static void tl_configure(void *d, xdg_toplevel *, int32_t w, int32_t h, wl_array *st)
{
    auto *c = (Cfg *)d;
    c->count++;
    c->w = w;
    c->h = h;
    c->states.assign((uint32_t *)st->data, (uint32_t *)((char *)st->data + st->size));
}
static void                        tl_close(void *, xdg_toplevel *) {}
static void                        tl_bounds(void *, xdg_toplevel *, int32_t, int32_t) {}
static void                        tl_caps(void *, xdg_toplevel *, wl_array *) {}
static const xdg_toplevel_listener tl_listener = {tl_configure, tl_close, tl_bounds, tl_caps};

// Wait until the app has had more than `count` configures.
static bool wait_cfg(App *a, Cfg *c, int count)
{
    long deadline = now_ms() + 2000;
    while (now_ms() < deadline) {
        if (wl_display_roundtrip(a->dpy) < 0) return false;
        if (c->count > count) return true;
        usleep(10000);
    }
    return false;
}

static bool open_raw(Viewer *v, const char *path, xwm_hello *hello)
{
    v->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(v->fd, (sockaddr *)&addr, sizeof(addr)) < 0) return false;
    Msg m;
    if (!viewer_wait_type(v, nullptr, XWM_MSG_HELLO, 2000, &m)) return false;
    if (hello) *hello = payload<xwm_hello>(m);
    return m.data.size() >= sizeof(xwm_hello);
}

// Whether the server closed the connection within timeout_ms (anything it
// sent first is skipped).
static bool closed_by_server(Viewer *v, int timeout_ms)
{
    long    deadline = now_ms() + timeout_ms;
    uint8_t buf[4096];
    while (now_ms() < deadline) {
        pollfd pfd{v->fd, POLLIN, 0};
        if (poll(&pfd, 1, 50) <= 0) continue;
        ssize_t r = read(v->fd, buf, sizeof(buf));
        if (r == 0 || (r < 0 && errno != EINTR && errno != EAGAIN)) return true;
    }
    return false;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];

    // 1.
    Viewer    old_v;
    xwm_hello hello{};
    CHECK(open_raw(&old_v, path, &hello), "HELLO");
    CHECK(hello.version == XWM_PROTOCOL_VERSION && hello.min_version == XWM_PROTOCOL_MIN_VERSION,
          "HELLO versions %u..%u (want %u..%u)", hello.min_version, hello.version,
          XWM_PROTOCOL_MIN_VERSION, XWM_PROTOCOL_VERSION);

    // 2.
    xwm_attach_ack too_old{XWM_PROTOCOL_MIN_VERSION - 1};
    viewer_send(&old_v, XWM_MSG_ATTACH_ACK, &too_old, sizeof(too_old));
    CHECK(closed_by_server(&old_v, 2000),
          "a viewer older than the server's oldest stays connected");
    viewer_close(&old_v);

    // 3.
    App a;
    if (!app_open(&a)) {
        fprintf(stderr, TEST_NAME ": can't connect the app\n");
        return 1;
    }
    Toplevel t;
    CHECK(map_toplevel(&a, &t, 32, 32, "version"), "toplevel");
    wl_display_roundtrip(a.dpy);

    Viewer new_v;
    CHECK(open_raw(&new_v, path, nullptr), "HELLO for a newer viewer");
    xwm_attach_ack newer{XWM_PROTOCOL_VERSION + 5};
    viewer_send(&new_v, XWM_MSG_ATTACH_ACK, &newer, sizeof(newer));
    CHECK(viewer_wait_type(&new_v, &a, XWM_MSG_SURFACE_NEW, 2000), "newer viewer: SURFACE_NEW");

    // 4. An unknown message, then one the server answers.
    uint8_t junk[12] = {1, 2, 3};
    viewer_send(&new_v, 0x7fff, junk, sizeof(junk));
    xwm_sel_request req{};
    req.request_id = 1;
    snprintf(req.mime, sizeof(req.mime), "text/plain");
    viewer_send(&new_v, XWM_MSG_SEL_REQ, &req, sizeof(req));
    CHECK(viewer_wait_type(&new_v, &a, XWM_MSG_SEL_DATA, 2000),
          "no answer after an unknown message");
    viewer_close(&new_v);

    // 6. Not attached yet
    wl_keyboard *kb = wl_seat_get_keyboard(a.seat);
    wl_keyboard_add_listener(kb, &kb_listener, nullptr);
    wl_display_roundtrip(a.dpy);
    Viewer early;
    CHECK(open_raw(&early, path, nullptr), "HELLO before ATTACH_ACK");
    xwm_input_key key{};
    key.key   = 30;
    key.state = 1;
    viewer_send(&early, XWM_MSG_INPUT_KEY, &key, sizeof(key));
    wl_surface_attach(t.surf, make_buffer(&a, 32, 32, 0xff00ff00), 0, 0);
    wl_surface_damage(t.surf, 0, 0, 32, 32);
    wl_surface_commit(t.surf);
    Msg  m;
    bool got = viewer_next(&early, &a, &m, 400);
    CHECK(!got, "message type 0x%x before ATTACH_ACK", m.type);
    wl_display_roundtrip(a.dpy);
    CHECK(keys == 0, "a key from a viewer that hasn't attached reached the app");
    xwm_attach_ack ack{XWM_PROTOCOL_VERSION};
    viewer_send(&early, XWM_MSG_ATTACH_ACK, &ack, sizeof(ack));
    CHECK(viewer_wait_type(&early, &a, XWM_MSG_SURFACE_NEW, 2000), "SURFACE_NEW after ATTACH_ACK");
    viewer_close(&early);

    // 7. Compression by version
    Viewer         v11, v12;
    xwm_attach_ack ack11{11}, ack12{12};
    CHECK(open_raw(&v11, path, nullptr) && open_raw(&v12, path, nullptr), "HELLO for 11 and 12");
    viewer_send(&v11, XWM_MSG_ATTACH_ACK, &ack11, sizeof(ack11));
    viewer_send(&v12, XWM_MSG_ATTACH_ACK, &ack12, sizeof(ack12));
    wl_display_roundtrip(a.dpy);
    wl_surface_attach(t.surf, make_buffer(&a, 32, 32, 0xff123456), 0, 0);
    wl_surface_damage(t.surf, 0, 0, 32, 32);
    wl_surface_commit(t.surf);
    Msg f11, f12;
    CHECK(viewer_wait_type(&v11, &a, XWM_MSG_FRAME, 2000, &f11), "v11: no FRAME");
    CHECK(viewer_wait_type(&v12, &a, XWM_MSG_FRAME, 2000, &f12), "v12: no FRAME");
    CHECK(payload<xwm_frame>(f11).encoding == XWM_ENC_ZLIB, "v11 got encoding %u, want ZLIB",
          payload<xwm_frame>(f11).encoding);
    CHECK(payload<xwm_frame>(f12).encoding == XWM_ENC_ZSTD, "v12 got encoding %u, want ZSTD",
          payload<xwm_frame>(f12).encoding);
    viewer_close(&v11);
    viewer_close(&v12);
    app_close(&a);

    // 8. Configure states.  One app at xdg_wm_base 6, one at 1.
    {
        Viewer v18;
        CHECK(viewer_connect(&v18, path, 18), "v18: attach");
        App      b, c;
        Toplevel tb, tc;
        Cfg      cb, cc;
        b.wm_version = 6;
        CHECK(app_open(&b) && app_open(&c), "configure apps");
        CHECK(map_toplevel(&b, &tb, 32, 32, "states-6"), "toplevel at 6");
        xdg_toplevel_add_listener(tb.tl, &tl_listener, &cb);
        Msg sn;
        CHECK(viewer_wait_type(&v18, &b, XWM_MSG_SURFACE_NEW, 2000, &sn), "v18: SURFACE_NEW 6");
        const uint32_t idb = payload<xwm_surface_new>(sn).surface_id;
        CHECK(map_toplevel(&c, &tc, 32, 32, "states-1"), "toplevel at 1");
        xdg_toplevel_add_listener(tc.tl, &tl_listener, &cc);
        CHECK(viewer_wait_type(&v18, &c, XWM_MSG_SURFACE_NEW, 2000, &sn), "v18: SURFACE_NEW 1");
        const uint32_t idc = payload<xwm_surface_new>(sn).surface_id;

        xwm_surface_configure cfg{};
        cfg.width  = 400;
        cfg.height = 300;
        cfg.state  = xwm_configure_state_bit(XDG_TOPLEVEL_STATE_ACTIVATED) |
                    xwm_configure_state_bit(XDG_TOPLEVEL_STATE_RESIZING) |
                    xwm_configure_state_bit(XDG_TOPLEVEL_STATE_TILED_LEFT) |
                    xwm_configure_state_bit(XDG_TOPLEVEL_STATE_SUSPENDED) |
                    xwm_configure_state_bit(XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT);
        int n          = cb.count;
        cfg.surface_id = idb;
        viewer_send(&v18, XWM_MSG_SURFACE_CONFIGURE, &cfg, sizeof(cfg));
        CHECK(wait_cfg(&b, &cb, n), "v18: no configure at 6");
        const std::vector<uint32_t> want6 = {
            XDG_TOPLEVEL_STATE_RESIZING, XDG_TOPLEVEL_STATE_ACTIVATED,
            XDG_TOPLEVEL_STATE_TILED_LEFT, XDG_TOPLEVEL_STATE_SUSPENDED};
        CHECK(cb.w == 400 && cb.h == 300 && cb.states == want6,
              "v18: app at 6 got %dx%d with %zu states, want 400x300 resizing, activated, "
              "tiled_left, suspended",
              cb.w, cb.h, cb.states.size());

        n              = cc.count;
        cfg.surface_id = idc;
        viewer_send(&v18, XWM_MSG_SURFACE_CONFIGURE, &cfg, sizeof(cfg));
        CHECK(wait_cfg(&c, &cc, n), "v18: no configure at 1");
        const std::vector<uint32_t> want1 = {XDG_TOPLEVEL_STATE_RESIZING,
                                             XDG_TOPLEVEL_STATE_ACTIVATED};
        CHECK(cc.states == want1, "v18: app at 1 got %zu states, want resizing, activated",
              cc.states.size());
        viewer_close(&v18);

        // A viewer at 17 sends one state.
        Viewer v17;
        CHECK(viewer_connect(&v17, path, 17), "v17: attach");
        CHECK(viewer_wait_type(&v17, &b, XWM_MSG_SURFACE_NEW, 2000), "v17: SURFACE_NEW");
        n              = cb.count;
        cfg.surface_id = idb;
        cfg.state      = XDG_TOPLEVEL_STATE_MAXIMIZED;
        viewer_send(&v17, XWM_MSG_SURFACE_CONFIGURE, &cfg, sizeof(cfg));
        CHECK(wait_cfg(&b, &cb, n), "v17: no configure");
        CHECK(cb.states == std::vector<uint32_t>{XDG_TOPLEVEL_STATE_MAXIMIZED},
              "v17: got %zu states, want maximized", cb.states.size());
        viewer_close(&v17);
        app_close(&b);
        app_close(&c);
    }

    // 5.
    CHECK(xwm_agree_version(10, 12, 10, 11) == 11, "10..12 with 10..11");
    CHECK(xwm_agree_version(10, 11, 10, 14) == 11, "10..11 with 10..14");
    CHECK(xwm_agree_version(12, 13, 10, 11) == 0, "10..11 with 12..13");
    CHECK(xwm_agree_version(10, 11, 12, 13) == 0, "12..13 with 10..11");

    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
