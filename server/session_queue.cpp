#include "session_impl.hpp"
#include <sys/socket.h>
#include <cerrno>
#include <cstdio>
#include <cstring>

// The session owns the connection and its event source. A failed write can
// disconnect a viewer synchronously, but only the session reaps it.
static void viewer_set_want_write(viewer_conn *v, bool want)
{
    if (v->want_write == want || !v->source) return;
    v->want_write = want;
    wl_event_source_fd_update(v->source, WL_EVENT_READABLE | (want ? WL_EVENT_WRITABLE : 0));
}

// Write as much of the queue as the socket accepts without blocking.
void viewer_flush(viewer_conn *v)
{
    while (!v->dead && !v->outq.empty()) {
        out_msg &m = v->outq.front();
        if (!m.buf) {
            // Placeholder FRAME: encode it now, from the latest snapshot (or
            // hand it to the worker and wait).
            if (!m.job) {
                auto buf = encode_frame_for_viewer(v, m.frame_surface, &m.job);
                if (!buf && !m.job) {
                    v->outq.pop_front(); // nothing left to send for that surface
                    continue;
                }
                m.buf = std::move(buf);
            }
            if (!m.buf) {
                if (!m.job->finished) {
                    // on_frame_worker_done flushes this viewer again.
                    viewer_set_want_write(v, false);
                    return;
                }
                msg_buf done = m.job->msg;
                m.job.reset();
                if (!done) {
                    // Discard any dependent strips. The next commit must
                    // restart with a complete image, including a legacy base.
                    viewer_forget_surface(v, m.frame_surface);
                    continue;
                }
                m.buf = std::move(done);
            }
            v->out_bytes += m.buf->size();
            // Same rule as viewer_enqueue: one message may exceed the limit,
            // a backlog behind it may not. A queued continuation
            // has no bytes until its turn at the front.
            if (v->out_bytes > v->sess->outbound_limit && v->out_bytes > m.buf->size()) {
                fprintf(stderr,
                        "session: viewer fd=%d backlog %zu bytes exceeds limit %zu, "
                        "disconnecting\n",
                        v->fd, v->out_bytes, v->sess->outbound_limit);
                viewer_disconnect(v);
                return;
            }
        }
        const uint8_t *p    = m.buf->data() + m.off;
        size_t         left = m.buf->size() - m.off;
        ssize_t        n    = send(v->fd, p, left, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                viewer_set_want_write(v, true);
                return;
            }
            fprintf(stderr, "session: write to viewer fd=%d failed: %s\n", v->fd, strerror(errno));
            viewer_disconnect(v);
            return;
        }
        m.off += (size_t)n;
        v->out_bytes -= (size_t)n;
        if (m.off == m.buf->size()) v->outq.pop_front();
    }
    if (!v->dead) viewer_set_want_write(v, false);
}

msg_buf build_msg(xwm_msg_type type, const void *payload, uint32_t len)
{
    auto           buf = std::make_shared<std::vector<uint8_t>>(sizeof(xwm_msg_header) + len);
    xwm_msg_header hdr{(uint32_t)type, len};
    memcpy(buf->data(), &hdr, sizeof(hdr));
    if (len > 0) memcpy(buf->data() + sizeof(hdr), payload, len);
    return buf;
}

// Build a message whose payload is `head` followed by `tail` without an
// intermediate copy.
msg_buf build_msg2(xwm_msg_type type, const void *head, size_t head_len, const void *tail,
                   size_t tail_len)
{
    if (head_len > UINT32_MAX || tail_len > UINT32_MAX - head_len) {
        fprintf(stderr, "session: outbound message of %zu bytes exceeds wire limit, dropped\n",
                head_len + tail_len);
        return nullptr;
    }
    uint32_t       len = (uint32_t)(head_len + tail_len);
    auto           buf = std::make_shared<std::vector<uint8_t>>(sizeof(xwm_msg_header) + len);
    xwm_msg_header hdr{(uint32_t)type, len};
    memcpy(buf->data(), &hdr, sizeof(hdr));
    if (head_len) memcpy(buf->data() + sizeof(hdr), head, head_len);
    if (tail_len) memcpy(buf->data() + sizeof(hdr) + head_len, tail, tail_len);
    return buf;
}

// Queue a pre-built message for a viewer and try to send it right away.
void viewer_enqueue(viewer_conn *v, msg_buf buf, uint64_t coalesce_key)
{
    if (v->dead || !buf) return;

    if (coalesce_key) {
        // Drop any older, not-yet-started message with the same key.  The
        // front entry may be partially written and must stay.
        for (size_t i = 0; i < v->outq.size(); ++i) {
            out_msg &m = v->outq[i];
            if (m.coalesce_key != coalesce_key || m.off != 0 || !m.buf) continue;
            v->out_bytes -= m.buf->size();
            v->outq.erase(v->outq.begin() + (ptrdiff_t)i);
            break; // invariant: at most one unstarted entry per key
        }
    }

    v->out_bytes += buf->size();
    v->outq.push_back({std::move(buf), 0, coalesce_key, 0});

    // A single message is always allowed, even one larger than the limit
    // (e.g. a full frame of a very large surface); the limit bounds backlog.
    // FRAMEs are encoded only at the front of the queue, so they add at most
    // one frame to the backlog.
    if (v->out_bytes > v->sess->outbound_limit && v->outq.size() > 1) {
        fprintf(stderr,
                "session: viewer fd=%d backlog %zu bytes exceeds limit %zu, "
                "disconnecting\n",
                v->fd, v->out_bytes, v->sess->outbound_limit);
        viewer_disconnect(v);
        return;
    }

    // If the socket is already known to be full, wait for WRITABLE.
    if (!v->want_write) viewer_flush(v);
}

void viewer_send(viewer_conn *v, xwm_msg_type type, const void *payload, uint32_t len)
{
    viewer_enqueue(v, build_msg(type, payload, len));
}

void viewers_broadcast(xwm_session *sess, const msg_buf &buf, uint64_t coalesce_key)
{
    if (!buf) return;
    // Index loop: viewer_enqueue may disconnect (but never erases) viewers.
    for (size_t i = 0; i < sess->viewers.size(); ++i)
        if (viewer_live(sess->viewers[i])) viewer_enqueue(sess->viewers[i], buf, coalesce_key);
}

// Window-management requests go to the primary viewer only.
void send_to_primary(xwm_session *sess, xwm_msg_type type, const void *payload, uint32_t len)
{
    if (viewer_conn *v = primary_viewer(sess)) viewer_send(v, type, payload, len);
}
