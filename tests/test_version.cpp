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
    xwm_sel_req req{};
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

    // 5.
    CHECK(xwm_agree_version(10, 12, 10, 11) == 11, "10..12 with 10..11");
    CHECK(xwm_agree_version(10, 11, 10, 14) == 11, "10..11 with 10..14");
    CHECK(xwm_agree_version(12, 13, 10, 11) == 0, "10..11 with 12..13");
    CHECK(xwm_agree_version(10, 11, 12, 13) == 0, "12..13 with 10..11");

    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
