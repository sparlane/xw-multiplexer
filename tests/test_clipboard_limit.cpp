/*
 * test_clipboard_limit: clipboard data read from an app is bounded, and
 * every viewer request gets exactly one answer.
 *
 * The app maps a toplevel (which gets keyboard focus) and sets a selection
 * offering text/plain.  The viewer (primary) then asks for it:
 *
 *  1. A small transfer arrives intact (SEL_DATA with the app's bytes).
 *  2. An app that writes more than XWM_MAX_SEL_DATA_BYTES: the server stops
 *     reading and answers with no data; it stays responsive.
 *  3. Many requests while the app holds every pipe open: the ones beyond
 *     the server's limit on reads in progress are answered at once with no
 *     data, the others when the app closes its pipes.  Every request gets
 *     one answer.
 *  4. A request after the selection is gone is answered with no data.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_clipboard_limit <viewer-socket-path>
 */
#define TEST_NAME "test_clipboard_limit"
#include "harness.hpp"

#include <signal.h>

static constexpr size_t SMALL_BYTES = 100000;
static constexpr int    MANY        = 24;

enum class SendMode { Small, Huge, Hold };
static SendMode         mode = SendMode::Small;
static std::vector<int> held_fds;

static void write_all_fd(int fd, size_t n)
{
    std::vector<uint8_t> chunk(65536);
    size_t               done = 0;
    while (done < n) {
        size_t want = std::min(chunk.size(), n - done);
        for (size_t i = 0; i < want; ++i) chunk[i] = (uint8_t)((done + i) % 251);
        ssize_t w = write(fd, chunk.data(), want);
        if (w < 0) {
            if (errno == EINTR) continue;
            return; // EPIPE: the server stopped reading
        }
        done += (size_t)w;
    }
}

static void ds_target(void *, wl_data_source *, const char *) {}
static void ds_send(void *, wl_data_source *, const char *, int32_t fd)
{
    switch (mode) {
    case SendMode::Small:
        write_all_fd(fd, SMALL_BYTES);
        close(fd);
        break;
    case SendMode::Huge:
        write_all_fd(fd, (size_t)XWM_MAX_SEL_DATA_BYTES + 100000);
        close(fd);
        break;
    case SendMode::Hold:
        held_fds.push_back(fd);
        break;
    }
}
static int                           cancelled = 0;
static void                          ds_cancelled(void *, wl_data_source *) { cancelled++; }
static void                          ds_dnd_drop(void *, wl_data_source *) {}
static void                          ds_dnd_finished(void *, wl_data_source *) {}
static void                          ds_action(void *, wl_data_source *, uint32_t) {}
static const wl_data_source_listener ds_listener = {ds_target,   ds_send,         ds_cancelled,
                                                    ds_dnd_drop, ds_dnd_finished, ds_action};

static Viewer viewer;

static uint64_t request(const char *mime)
{
    static uint64_t id = 0;
    xwm_sel_request req{};
    req.request_id = ++id;
    snprintf(req.mime, sizeof(req.mime), "%s", mime);
    viewer_send(&viewer, XWM_MSG_SEL_REQ, &req, sizeof(req));
    return id;
}

static bool next_sel_data(App *a, xwm_sel_reply *hdr, std::vector<uint8_t> *data, int timeout)
{
    Msg m;
    if (!viewer_wait_type(&viewer, a, XWM_MSG_SEL_DATA, timeout, &m)) return false;
    *hdr = payload<xwm_sel_reply>(m);
    if (data) data->assign(m.data.begin() + sizeof(xwm_sel_reply), m.data.end());
    return true;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    CHECK(viewer_connect(&viewer, argv[1]), "viewer connect");

    App a;
    if (!app_open(&a) || !a.seat || !a.ddm) {
        fprintf(stderr, TEST_NAME ": can't connect the app\n");
        return 1;
    }
    Toplevel t;
    CHECK(map_toplevel(&a, &t, 64, 64, "clipboard"), "toplevel");
    CHECK(viewer_wait_type(&viewer, &a, XWM_MSG_SURFACE_NEW, 2000), "SURFACE_NEW");

    // The new toplevel has keyboard focus: its client may set the selection.
    wl_data_device *dd  = wl_data_device_manager_get_data_device(a.ddm, a.seat);
    wl_data_source *src = wl_data_device_manager_create_data_source(a.ddm);
    wl_data_source_add_listener(src, &ds_listener, nullptr);
    wl_data_source_offer(src, "text/plain");
    wl_data_device_set_selection(dd, src, 0);
    CHECK(viewer_wait_type(&viewer, &a, XWM_MSG_SEL_OFFER, 2000), "SEL_OFFER");

    // 1. Small transfer
    xwm_sel_reply        hdr{};
    std::vector<uint8_t> data;
    mode = SendMode::Small;
    request("text/plain");
    CHECK(next_sel_data(&a, &hdr, &data, 3000), "SEL_DATA for a small transfer");
    bool intact = hdr.nbytes == SMALL_BYTES && data.size() == SMALL_BYTES;
    for (size_t i = 0; intact && i < data.size(); ++i) intact = data[i] == (uint8_t)(i % 251);
    CHECK(intact, "small transfer: %u bytes (want %zu), content %s", hdr.nbytes, SMALL_BYTES,
          intact ? "ok" : "wrong");

    // 2. Too big: no data, and the server is still there
    mode = SendMode::Huge;
    request("text/plain");
    CHECK(next_sel_data(&a, &hdr, &data, 10000), "SEL_DATA for an oversized transfer");
    CHECK(hdr.nbytes == 0 && data.empty(), "oversized transfer sent %u bytes (want 0)", hdr.nbytes);
    CHECK(wl_display_roundtrip(a.dpy) >= 0, "app roundtrip after the oversized transfer");

    // Complete the second pipe first. Its bytes must carry the second ID.
    mode           = SendMode::Hold;
    uint64_t ids[] = {request("text/plain"), request("text/plain")};
    CHECK(!next_sel_data(&a, &hdr, nullptr, 300) && held_fds.size() == 2,
          "same-type requests did not start concurrently");
    if (held_fds.size() == 2) {
        for (int i : {1, 0}) {
            uint8_t byte = (uint8_t)('a' + i);
            CHECK(write(held_fds[i], &byte, 1) == 1, "write held pipe");
            close(held_fds[i]);
            CHECK(next_sel_data(&a, &hdr, &data, 2000) && hdr.request_id == ids[i] &&
                      data.size() == 1 && data.front() == byte,
                  "misidentified reply %d", i);
        }
    } else {
        for (int fd : held_fds) close(fd);
    }
    held_fds.clear();

    // 3. Many requests, pipes held open
    mode = SendMode::Hold;
    for (int i = 0; i < MANY; ++i) request("text/plain");
    int answered = 0;
    while (next_sel_data(&a, &hdr, nullptr, 500)) {
        CHECK(hdr.nbytes == 0, "refused request answered with %u bytes", hdr.nbytes);
        answered++;
    }
    CHECK(answered > 0 && answered < MANY,
          "%d of %d requests answered while every pipe is held (want some, not all)", answered,
          MANY);
    for (int fd : held_fds) close(fd);
    CHECK((int)held_fds.size() + answered == MANY, "the app was asked %zu times, %d refused",
          held_fds.size(), answered);
    held_fds.clear();
    while (answered < MANY && next_sel_data(&a, &hdr, nullptr, 2000)) answered++;
    CHECK(answered == MANY, "%d of %d requests answered", answered, MANY);
    CHECK(!next_sel_data(&a, &hdr, nullptr, 300), "more answers than requests");

    // An older viewer may pipeline requests without IDs. Let the first
    // read finish before asking the app for the second, then promote back.
    Viewer old;
    CHECK(viewer_connect(&old, argv[1], 25), "legacy viewer");
    xwm_input_key key{};
    key.key   = 30;
    key.state = WL_KEYBOARD_KEY_STATE_PRESSED;
    viewer_send(&old, XWM_MSG_INPUT_KEY, &key, sizeof(key));
    xwm_sel_req legacy{"text/plain"};
    for (int i = 0; i < 2; ++i) viewer_send(&old, XWM_MSG_SEL_REQ, &legacy, sizeof(legacy));
    for (char byte : {'a', 'b'}) {
        Msg msg;
        CHECK(!viewer_wait_type(&old, &a, XWM_MSG_SEL_DATA, 300) && held_fds.size() == 1,
              "legacy reads not serialized");
        if (held_fds.empty()) break;
        CHECK(write(held_fds.front(), &byte, 1) == 1, "write legacy byte");
        close(held_fds.front());
        held_fds.erase(held_fds.begin());
        CHECK(viewer_wait_type(&old, &a, XWM_MSG_SEL_DATA, 2000, &msg) &&
                  msg.data.size() == sizeof(xwm_sel_data_hdr) + 1 &&
                  msg.data.back() == (uint8_t)byte,
              "wrong legacy reply");
    }
    viewer_close(&old);
    viewer_send(&viewer, XWM_MSG_INPUT_KEY, &key, sizeof(key));
    key.state = WL_KEYBOARD_KEY_STATE_RELEASED;
    viewer_send(&viewer, XWM_MSG_INPUT_KEY, &key, sizeof(key));

    // 4. No selection any more
    uint64_t cancelled_id = request("text/plain");
    CHECK(!next_sel_data(&a, &hdr, nullptr, 300) && held_fds.size() == 1, "held request");
    wl_data_device_set_selection(dd, nullptr, 0);
    wl_data_source_destroy(src);
    CHECK(next_sel_data(&a, &hdr, nullptr, 2000) && hdr.request_id == cancelled_id && !hdr.nbytes,
          "clearing the selection did not fail the held request");
    for (int fd : held_fds) {
        CHECK(write(fd, "x", 1) < 0 && errno == EPIPE, "source pipe still open after clear");
        close(fd);
    }
    CHECK(viewer_wait_type(&viewer, &a, XWM_MSG_SEL_CLEAR, 2000), "SEL_CLEAR");
    request("text/plain");
    CHECK(next_sel_data(&a, &hdr, nullptr, 2000) && hdr.nbytes == 0,
          "request with no selection answered with no data");

    app_close(&a);
    viewer_close(&viewer);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
