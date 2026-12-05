#include "session.hpp"
#include "session_impl.hpp"
#include "state.hpp"
#include "../common/wire.hpp"
#include <wayland-server.h>
#include "data_device.hpp"

#include <algorithm>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Async pipe read — used for sel/DnD data from app's wl_data_source.send event
// ---------------------------------------------------------------------------
struct pending_read {
    xwm_session            *sess;
    int                     read_fd;
    uint64_t                viewer_id; // viewer to respond to (0 = none)
    bool                    is_dnd;    // XWM_MSG_DND_DATA vs XWM_MSG_SEL_DATA
    char                    mime[128];
    std::vector<uint8_t>    data;
    struct wl_event_source *source;
};

// ---------------------------------------------------------------------------
// Async pipe-read callback (for outgoing clipboard / DnD data from the app)
// ---------------------------------------------------------------------------
static int on_pipe_readable(int /*fd*/, uint32_t mask, void *data)
{
    auto *pr = (pending_read *)data;

    if (mask & WL_EVENT_READABLE) {
        uint8_t buf[4096];
        ssize_t n;
        for (;;) {
            n = read(pr->read_fd, buf, sizeof(buf));
            if (n > 0) {
                pr->data.insert(pr->data.end(), buf, buf + (size_t)n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        // Not at EOF yet (EAGAIN): keep waiting for more data or the hangup.
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    }

    // Pipe closed by app (or error) — send whatever we read to the viewer
    wl_event_source_remove(pr->source);
    pr->source = nullptr;
    close(pr->read_fd);
    pr->read_fd = -1;

    if (viewer_conn *v = viewer_by_id(pr->sess, pr->viewer_id)) {
        xwm_sel_data_hdr hdr{};
        memcpy(hdr.mime, pr->mime, sizeof(hdr.mime));
        hdr.mime[sizeof(hdr.mime) - 1] = '\0';
        hdr.nbytes                     = (uint32_t)pr->data.size();

        auto msg_type = pr->is_dnd ? XWM_MSG_DND_DATA : XWM_MSG_SEL_DATA;
        viewer_enqueue(v,
                       build_msg2(msg_type, &hdr, sizeof(hdr), pr->data.data(), pr->data.size()));
    }

    // Remove from session's list
    auto &vec = pr->sess->pending_reads;
    vec.erase(std::remove(vec.begin(), vec.end(), pr), vec.end());
    delete pr;
    return 0;
}

// ---------------------------------------------------------------------------
// Start an async pipe read: send wl_data_source.send to the app and register
// the read end with the event loop.
// ---------------------------------------------------------------------------
void begin_source_read(xwm_session *sess, struct wl_resource *source_res, const char *mime,
                       uint64_t viewer_id, bool is_dnd)
{
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) < 0) return;
    // Only the read end needs to be non-blocking; write end is for the app
    int flags = fcntl(pipefd[1], F_GETFL, 0);
    if (flags >= 0) fcntl(pipefd[1], F_SETFL, flags & ~O_NONBLOCK);

    wl_data_source_send_send(source_res, mime, pipefd[1]);
    close(pipefd[1]);

    auto *pr      = new pending_read{};
    pr->sess      = sess;
    pr->read_fd   = pipefd[0];
    pr->viewer_id = viewer_id;
    pr->is_dnd    = is_dnd;
    strncpy(pr->mime, mime, sizeof(pr->mime) - 1);
    pr->source = wl_event_loop_add_fd(wl_display_get_event_loop(sess->state->display), pipefd[0],
                                      WL_EVENT_READABLE | WL_EVENT_HANGUP, on_pipe_readable, pr);
    sess->pending_reads.push_back(pr);
}

void session_clipboard_destroy(xwm_session *sess)
{
    // Cancel any outstanding pipe reads
    for (auto *pr : sess->pending_reads) {
        if (pr->source) {
            wl_event_source_remove(pr->source);
            pr->source = nullptr;
        }
        if (pr->read_fd >= 0) {
            close(pr->read_fd);
            pr->read_fd = -1;
        }
        delete pr;
    }
    sess->pending_reads.clear();
}

// ---------------------------------------------------------------------------
// Clipboard / DnD senders
// ---------------------------------------------------------------------------

void session_send_sel_offer(struct xwm_state *state, const uint8_t *payload, uint32_t len)
{
    auto *sess = state->session;
    if (!sess) return;
    send_to_primary(sess, XWM_MSG_SEL_OFFER, payload, len);
}

void session_send_sel_clear(struct xwm_state *state)
{
    auto *sess = state->session;
    if (!sess) return;
    send_to_primary(sess, XWM_MSG_SEL_CLEAR, nullptr, 0);
}

uint64_t session_send_sel_fetch(struct xwm_state *state, const char *mime)
{
    auto *sess = state->session;
    if (!sess) return 0;
    viewer_conn *v = primary_viewer(sess);
    if (!v) return 0;
    xwm_sel_req req{};
    strncpy(req.mime, mime, sizeof(req.mime) - 1);
    viewer_send(v, XWM_MSG_SEL_FETCH, &req, sizeof(req));
    // viewer_send may have disconnected it (queue limit); then nobody will answer.
    return v->dead ? 0 : v->id;
}

void session_send_dnd_start(struct xwm_state *state, const std::vector<uint8_t> &payload)
{
    auto *sess = state->session;
    if (!sess) return;
    send_to_primary(sess, XWM_MSG_DND_START, payload.data(), (uint32_t)payload.size());
}

void session_send_dnd_cancel(struct xwm_state *state)
{
    auto *sess = state->session;
    if (!sess) return;
    send_to_primary(sess, XWM_MSG_DND_CANCEL, nullptr, 0);
}
