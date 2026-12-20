// Exercise the viewer's GLib writes with real pipes and a mock server socket.
#include "../viewer/clipboard_sends.hpp"
#include "../viewer/connection.hpp"
#include <glib-unix.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <csignal>
#include <cstdio>

static int               server;
static ViewerConnection &viewer()
{
    static ViewerConnection conn;
    return conn;
}

static uint64_t expect_request(xwm_msg_type type, uint32_t version = 25)
{
    while (viewer().pending()) g_main_context_iteration(nullptr, true);
    xwm_msg_header  h{};
    xwm_sel_request req{};
    g_assert_cmpint(recv(server, &h, sizeof(h), MSG_WAITALL), ==, sizeof(h));
    g_assert_cmpuint(h.msg_type, ==, type);
    g_assert_cmpuint(h.payload_length, ==, xwm_request_size(version));
    g_assert_cmpint(recv(server, &req, h.payload_length, MSG_WAITALL), ==, h.payload_length);
    g_assert_cmpstr(req.mime, ==, "text/plain");
    return req.request_id;
}

static std::vector<uint8_t> payload(size_t n)
{
    xwm_sel_data_hdr     hdr{"text/plain", (uint32_t)n};
    std::vector<uint8_t> data(sizeof(hdr) + n);
    memcpy(data.data(), &hdr, sizeof(hdr));
    for (size_t i = 0; i < n; ++i) data[sizeof(hdr) + i] = (uint8_t)(i * 17 + (i >> 10u));
    return data;
}

// While the destination is full, dispatch a frame through the viewer's
// socket reader and send a key from an independent main-loop source.
static void check_responsive()
{
    bool got_frame = false, sent_key = false;
    g_unix_fd_add(
        viewer().fd(), G_IO_IN,
        [](int, GIOCondition, gpointer data) {
            xwm_msg_header       h{};
            std::vector<uint8_t> bytes;
            g_assert_true(viewer().read_available(4096));
            g_assert_cmpint(viewer().next_message(&h, &bytes, 4096), ==, 1);
            g_assert_cmpuint(h.msg_type, ==, XWM_MSG_FRAME);
            *static_cast<bool *>(data) = true;
            return G_SOURCE_REMOVE;
        },
        &got_frame);
    g_idle_add(
        [](gpointer data) {
            xwm_input_key key{};
            key.key   = 30;
            key.state = 1;
            g_assert_true(viewer().enqueue(XWM_MSG_INPUT_KEY, &key, sizeof(key)));
            *static_cast<bool *>(data) = true;
            return G_SOURCE_REMOVE;
        },
        &sent_key);
    struct {
        xwm_frame frame;
        uint32_t  pixel;
    } frame{{1, 1, 1, 0, 0, 0, 4, 1}, 0xff123456};
    g_assert_true(xwm_send(server, XWM_MSG_FRAME, &frame, sizeof(frame)));
    while (!got_frame || !sent_key || viewer().pending()) g_main_context_iteration(nullptr, true);
    xwm_msg_header h{};
    xwm_input_key  key{};
    g_assert_cmpint(recv(server, &h, sizeof(h), MSG_WAITALL), ==, sizeof(h));
    g_assert_cmpuint(h.msg_type, ==, XWM_MSG_INPUT_KEY);
    g_assert_cmpint(recv(server, &key, sizeof(key), MSG_WAITALL), ==, sizeof(key));
    g_assert_cmpuint(key.key, ==, 30);
}

static void slow_reader(xwm_msg_type request, xwm_msg_type reply, int flags)
{
    ClipboardSends sends;
    int            p[2];
    g_assert_cmpint(pipe2(p, flags), ==, 0);
    g_assert_cmpint(fcntl(p[1], F_SETPIPE_SZ, 4096), >, 0);
    g_assert_cmpint(fcntl(p[0], F_SETFL, O_NONBLOCK), ==, 0);
    sends.request(&viewer(), reply, "text/plain", p[1]);
    expect_request(request);
    const size_t n = 128 * 1024 + 37;
    sends.deliver(reply, payload(n)); // the wire buffer dies before the first write
    g_main_context_iteration(nullptr, true);
    check_responsive();

    std::vector<uint8_t> received;
    for (;;) {
        uint8_t buf[1021];
        ssize_t count = read(p[0], buf, sizeof(buf));
        if (!count) break;
        if (count > 0)
            received.insert(received.end(), buf, buf + count);
        else
            g_assert_cmpint(errno, ==, EAGAIN);
        usleep(500);
        g_main_context_iteration(nullptr, false);
    }
    auto expected = payload(n);
    g_assert_cmpmem(received.data(), received.size(), expected.data() + sizeof(xwm_sel_data_hdr),
                    n);
    close(p[0]);
}

static void check_cleanup()
{
    int p[2];
    for (int i = 0; i < 3; ++i) {
        g_assert_cmpint(pipe2(p, O_NONBLOCK), ==, 0);
        {
            ClipboardSends sends;
            sends.request(&viewer(), XWM_MSG_SEL_DATA, "text/plain", p[1]);
            expect_request(XWM_MSG_SEL_REQ);
            sends.deliver(XWM_MSG_SEL_DATA, payload(size_t{256} * 1024));
            g_main_context_iteration(nullptr, true);
            if (i == 0) {
                close(p[0]); // early reader close
                g_main_context_iteration(nullptr, true);
            } else if (i == 1) {
                sends.cancel(XWM_MSG_PSEL_DATA);
                g_assert_cmpint(fcntl(p[1], F_GETFD), >=, 0);
                sends.cancel(XWM_MSG_SEL_DATA);
            } // otherwise destroy the viewer with an active watch
            if (i != 2) g_assert_cmpint(fcntl(p[1], F_GETFD), ==, -1);
        }
        if (i != 0) close(p[0]);
        g_assert_cmpint(fcntl(p[1], F_GETFD), ==, -1);
        g_assert_false(g_main_context_iteration(nullptr, false));
    }
}

static void check_limits()
{
    for (bool waiting : {true, false}) {
        ClipboardSends   sends;
        auto             bytes = payload(waiting ? 0 : XWM_MAX_SEL_DATA_BYTES);
        std::vector<int> readers;
        int              limit = waiting ? 64 : 4;
        for (int i = 0; i <= limit; ++i) {
            int p[2];
            g_assert_cmpint(pipe2(p, O_NONBLOCK), ==, 0);
            readers.push_back(p[0]);
            sends.request(&viewer(), XWM_MSG_SEL_DATA, "text/plain", p[1]);
            if (!waiting || i == 0) expect_request(XWM_MSG_SEL_REQ);
            if (!waiting) sends.deliver(XWM_MSG_SEL_DATA, bytes);
            char c;
            g_assert_cmpint(read(p[0], &c, 1), ==, i == limit ? 0 : -1);
        }
        sends.cancel(XWM_MSG_SEL_DATA);
        for (int fd : readers) {
            // Dispatching later requests can already have filled earlier pipes.
            // Cancellation closes the writer but leaves those bytes readable.
            char    buf[4096];
            ssize_t n;
            do {
                n = read(fd, buf, sizeof(buf));
            } while (n > 0);
            g_assert_cmpint(n, ==, 0);
            close(fd);
        }
    }
}

static void check_matching(xwm_msg_type request, xwm_msg_type reply)
{
    ClipboardSends sends;
    sends.set_version(26);
    int      pipes[2][2];
    uint64_t ids[2];
    for (int i = 0; i < 2; ++i) {
        g_assert_cmpint(pipe(pipes[i]), ==, 0);
        sends.request(&viewer(), reply, "text/plain", pipes[i][1]);
        ids[i] = expect_request(request, 26);
        g_assert_cmpuint(ids[i], !=, 0);
    }
    g_assert_cmpuint(ids[0], !=, ids[1]);
    for (int i : {1, 0}) {
        xwm_sel_reply        hdr{"text/plain", 1, ids[i]};
        std::vector<uint8_t> bytes(sizeof(hdr) + 1, (uint8_t)('a' + i));
        memcpy(bytes.data(), &hdr, sizeof(hdr));
        sends.deliver(reply, bytes);
        sends.deliver(reply, bytes); // a duplicate must never consume another request
        g_main_context_iteration(nullptr, true);
        uint8_t c;
        g_assert_cmpint(read(pipes[i][0], &c, 1), ==, 1);
        g_assert_cmpint(c, ==, 'a' + i);
        close(pipes[i][0]);
    }
}

static void check_legacy()
{
    ClipboardSends sends;
    sends.set_version(25);
    int first[2], second[2];
    g_assert_cmpint(pipe(first), ==, 0);
    g_assert_cmpint(pipe(second), ==, 0);
    sends.request(&viewer(), XWM_MSG_SEL_DATA, "text/plain", first[1]);
    expect_request(XWM_MSG_SEL_REQ);
    sends.cancel(XWM_MSG_SEL_DATA);
    char c;
    g_assert_cmpint(read(first[0], &c, 1), ==, 0);
    close(first[0]);
    sends.request(&viewer(), XWM_MSG_SEL_DATA, "text/plain", second[1]);
    g_assert_false(viewer().pending());
    g_assert_cmpint(recv(server, &c, 1, MSG_DONTWAIT), ==, -1);
    g_assert_cmpint(errno, ==, EAGAIN);
    sends.deliver(XWM_MSG_SEL_DATA, payload(2)); // discard the late reply
    expect_request(XWM_MSG_SEL_REQ);
    sends.deliver(XWM_MSG_SEL_DATA, payload(0));
    g_assert_cmpint(read(second[0], &c, 1), ==, 0);
    close(second[0]);
}

static void check_timeout()
{
    ClipboardRequests requests;
    int               p[2];
    g_assert_cmpint(pipe(p), ==, 0);
    xwm_sel_request req{};
    g_assert_true(requests.add(26, XWM_MSG_SEL_FETCHED, "text/plain", p[1], req));
    requests.expire(ClipboardRequests::Clock::now() + std::chrono::seconds(16));
    char c;
    g_assert_cmpint(read(p[0], &c, 1), ==, 0);
    g_assert_false(requests.waiting());
    close(p[0]);
}

int main()
{
    alarm(15);
    signal(SIGPIPE, SIG_IGN);
    int sv[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    server = sv[0];
    viewer().adopt_fd(sv[1]);
    slow_reader(XWM_MSG_SEL_REQ, XWM_MSG_SEL_DATA, 0);
    slow_reader(XWM_MSG_PSEL_REQ, XWM_MSG_PSEL_DATA, O_NONBLOCK);
    slow_reader(XWM_MSG_DND_DATA_REQ, XWM_MSG_DND_DATA, 0);
    check_matching(XWM_MSG_SEL_REQ, XWM_MSG_SEL_DATA);
    check_matching(XWM_MSG_PSEL_REQ, XWM_MSG_PSEL_DATA);
    check_matching(XWM_MSG_DND_DATA_REQ, XWM_MSG_DND_DATA);
    check_legacy();
    check_timeout();
    check_cleanup();
    check_limits();
    close(server);
    puts("test_clipboard_sends: OK");
}
