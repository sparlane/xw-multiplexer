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
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_version <viewer-socket-path>
 */
#define TEST_NAME "test_version"
#include "harness.hpp"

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
