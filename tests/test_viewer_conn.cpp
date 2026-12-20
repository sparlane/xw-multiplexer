/*
 * test_viewer_conn: unit test for the viewer's non-blocking socket I/O
 * (viewer/connection.cpp).  No compositor needed.
 *
 * A writer process dribbles messages over a socketpair: headers split across
 * writes, a 3 MiB payload in uneven chunks, several small messages coalesced
 * into one write.  The reader polls, calls read_available() with a small
 * per-wakeup cap (forcing partial reads mid-message), and checks every
 * message arrives intact and in order.  Also checks the oversized-payload
 * guard and EOF reporting.
 */
#include "../viewer/connection.hpp"
#include <sys/socket.h>
#include <sys/wait.h>
#include <poll.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <algorithm>

static std::vector<uint8_t> make_msg(uint32_t type, size_t len, uint8_t seed)
{
    std::vector<uint8_t> m(sizeof(xwm_msg_header) + len);
    xwm_msg_header       h{type, (uint32_t)len};
    memcpy(m.data(), &h, sizeof(h));
    for (size_t i = 0; i < len; i++) m[sizeof(h) + i] = (uint8_t)(seed + i * 7 + (i >> 11));
    return m;
}

static void dribble(int fd, const std::vector<uint8_t> &m, size_t chunk)
{
    for (size_t off = 0; off < m.size(); off += chunk) {
        size_t n = std::min(chunk, m.size() - off);
        if (!write_all(fd, m.data() + off, n)) _exit(2);
        usleep(200);
    }
}

// Force partial writes with a tiny send buffer and leave the peer paused
// until an independent GLib callback has queued the key release.
static void test_writer()
{
    int sv[2], size = 4096;
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    g_assert_cmpint(setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)), ==, 0);
    ViewerConnection conn;
    conn.adopt_fd(sv[0]);
    std::vector<uint8_t> expected;
    auto                 append = [&](xwm_msg_type type, const void *data, uint32_t len) {
        xwm_msg_header h{uint32_t(type), len};
        auto           start = expected.size();
        expected.resize(start + sizeof(h) + len);
        memcpy(expected.data() + start, &h, sizeof(h));
        memcpy(expected.data() + start + sizeof(h), data, len);
    };
    xwm_input_key key{};
    key.key   = 30;
    key.state = 1;
    g_assert_true(conn.enqueue(XWM_MSG_INPUT_KEY, &key, sizeof(key)));
    append(XWM_MSG_INPUT_KEY, &key, sizeof(key));
    auto clip = make_msg(XWM_MSG_SEL_FETCHED, size_t{3} * 1024 * 1024, 7);
    g_assert_true(conn.enqueue(XWM_MSG_SEL_FETCHED, clip.data() + sizeof(xwm_msg_header),
                               clip.size() - sizeof(xwm_msg_header)));
    expected.insert(expected.end(), clip.begin(), clip.end());
    g_main_context_iteration(nullptr, true);
    g_assert_true(conn.pending());
    xwm_input_ptr ptr{};
    ptr.event_type = XWM_PTR_MOTION;
    for (int i = 0; i < 5000; ++i) {
        ptr.x = i;
        g_assert_true(conn.enqueue(XWM_MSG_INPUT_PTR, &ptr, sizeof(ptr)));
    }
    append(XWM_MSG_INPUT_PTR, &ptr, sizeof(ptr));
    ptr.surface_id = 2;
    g_assert_true(conn.enqueue(XWM_MSG_INPUT_PTR, &ptr, sizeof(ptr)));
    append(XWM_MSG_INPUT_PTR, &ptr, sizeof(ptr));
    key.state = 0;
    append(XWM_MSG_INPUT_KEY, &key, sizeof(key));
    g_idle_add(
        [](gpointer data) {
            xwm_input_key release{};
            release.key = 30;
            g_assert_true(static_cast<ViewerConnection *>(data)->enqueue(
                XWM_MSG_INPUT_KEY, &release, sizeof(release)));
            return G_SOURCE_REMOVE;
        },
        &conn);
    while (g_main_context_iteration(nullptr, false)) {}
    g_assert_true(conn.pending());
    ++ptr.x;
    g_assert_true(conn.enqueue(XWM_MSG_INPUT_PTR, &ptr, sizeof(ptr)));
    append(XWM_MSG_INPUT_PTR, &ptr, sizeof(ptr));

    std::vector<uint8_t> received(expected.size());
    size_t               off = 0;
    while (off < received.size()) {
        g_main_context_iteration(nullptr, false);
        auto n = recv(sv[1], received.data() + off, received.size() - off, MSG_DONTWAIT);
        if (n < 0 && errno == EAGAIN) continue;
        g_assert_cmpint(n, >, 0);
        off += size_t(n);
    }
    g_assert_false(conn.pending());
    g_assert_cmpmem(received.data(), received.size(), expected.data(), expected.size());

    g_assert_true(conn.enqueue(XWM_MSG_SEL_FETCHED, clip.data(), clip.size()));
    g_main_context_iteration(nullptr, true);
    g_assert_true(conn.pending());
    close(sv[1]);
    g_main_context_iteration(nullptr, true);
    g_assert_false(conn.pending());
    g_assert_false(conn.enqueue(XWM_MSG_DND_CANCEL, nullptr, 0));
}

static void test_overflow()
{
    int sv[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    ViewerConnection conn;
    conn.adopt_fd(sv[0]);
    for (int i = 0; i < 4096; ++i) g_assert_true(conn.enqueue(XWM_MSG_DND_CANCEL, nullptr, 0));
    g_assert_false(conn.enqueue(XWM_MSG_DND_CANCEL, nullptr, 0));
    g_assert_false(conn.pending());
    char c;
    g_assert_cmpint(recv(sv[1], &c, 1, MSG_DONTWAIT), ==, 0);
    close(sv[1]);
}

int main()
{
    alarm(20);
    test_writer();
    test_overflow();
    struct Spec {
        uint32_t type;
        size_t   len;
        uint8_t  seed;
        size_t   chunk;
    };
    const Spec specs[] = {
        {0x01, 68, 1, 3},                           // header split 3+3+2...
        {0x12, (size_t)3 * 1024 * 1024, 2, 100003}, // big, uneven chunks
        {0x13, 0, 3, 1},                            // empty payload, 1-byte writes
        {0x14, 260, 4, 4096},
    };
    const size_t nspec = sizeof(specs) / sizeof(specs[0]);

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("socketpair");
        return 1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(sv[0]);
        for (auto &s : specs) dribble(sv[1], make_msg(s.type, s.len, s.seed), s.chunk);
        // Three small messages in a single write.
        std::vector<uint8_t> batch;
        for (uint8_t i = 0; i < 3; i++) {
            auto m = make_msg(0x20, 32, (uint8_t)(10 + i));
            batch.insert(batch.end(), m.begin(), m.end());
        }
        write_all(sv[1], batch.data(), batch.size());
        // Finally an oversized header, then EOF.
        xwm_msg_header big{0x12, 0x7fffffff};
        write_all(sv[1], &big, sizeof(big));
        close(sv[1]);
        _exit(0);
    }
    close(sv[1]);

    ViewerConnection conn;
    conn.adopt_fd(sv[0]);

    size_t expect_idx     = 0; // index into specs, then 3 batch messages
    size_t total_expected = nspec + 3;
    bool   saw_oversize = false, saw_eof = false;
    int    fail = 0;

    while (!saw_oversize) {
        struct pollfd p = {sv[0], POLLIN, 0};
        if (poll(&p, 1, 5000) <= 0) {
            fprintf(stderr, "timeout\n");
            fail = 1;
            break;
        }
        bool           alive = conn.read_available((size_t)64 * 1024); // small cap: partial reads
        xwm_msg_header h;
        std::vector<uint8_t> payload;
        int                  r;
        while ((r = conn.next_message(&h, &payload, 16 * 1024 * 1024)) > 0) {
            std::vector<uint8_t> want;
            if (expect_idx < nspec)
                want =
                    make_msg(specs[expect_idx].type, specs[expect_idx].len, specs[expect_idx].seed);
            else if (expect_idx < total_expected)
                want = make_msg(0x20, 32, (uint8_t)(10 + expect_idx - nspec));
            else {
                fprintf(stderr, "unexpected extra message\n");
                fail = 1;
                break;
            }
            xwm_msg_header wh;
            memcpy(&wh, want.data(), sizeof(wh));
            if (h.msg_type != wh.msg_type || h.payload_length != wh.payload_length ||
                payload.size() != wh.payload_length ||
                (!payload.empty() &&
                 memcmp(payload.data(), want.data() + sizeof(wh), payload.size()) != 0)) {
                fprintf(stderr, "message %zu mismatch (type %u len %u)\n", expect_idx, h.msg_type,
                        h.payload_length);
                fail = 1;
            }
            expect_idx++;
        }
        if (r < 0) saw_oversize = true;
        if (!alive) {
            saw_eof = true;
            if (!saw_oversize) break;
        }
        if (fail) break;
    }
    // Drain to EOF after the oversized header.
    for (int i = 0; i < 100 && !saw_eof; i++) {
        struct pollfd p = {sv[0], POLLIN, 0};
        poll(&p, 1, 50);
        if (!conn.read_available((size_t)64 * 1024)) saw_eof = true;
    }

    int st = 0;
    waitpid(pid, &st, 0);

    if (fail || expect_idx != total_expected || !saw_oversize || !saw_eof || !WIFEXITED(st) ||
        WEXITSTATUS(st) != 0) {
        fprintf(stderr, "test_viewer_conn: FAIL (got %zu/%zu messages, oversize=%d eof=%d)\n",
                expect_idx, total_expected, saw_oversize, saw_eof);
        return 1;
    }
    printf("test_viewer_conn: OK (%zu messages)\n", expect_idx);
    return 0;
}
