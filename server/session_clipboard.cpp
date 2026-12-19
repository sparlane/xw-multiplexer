#include "session.hpp"
#include "session_impl.hpp"
#include "state.hpp"
#include "../common/wire.hpp"
#include <wayland-server.h>
#include "data_device.hpp"
#include "primary-selection-unstable-v1-server.h"

#include <algorithm>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Async pipe read — used for sel/DnD data from app's wl_data_source.send event
// ---------------------------------------------------------------------------
struct pending_read {
    viewer_conn         *viewer; // cancelled before this viewer is reaped
    xwm_source_kind      kind;
    xwm_sel_request      req;
    int                  fd;
    wl_event_source     *source = nullptr;
    wl_event_source     *timer  = nullptr;
    std::vector<uint8_t> data;
    unsigned             queued = 0; // identical legacy requests awaiting their turn
};

static constexpr size_t MAX_PENDING_READS = 16;

static void send_source_data(viewer_conn *v, xwm_source_kind kind, const xwm_sel_request &req,
                             const std::vector<uint8_t> &bytes)
{
    if (v->dead) return;
    xwm_sel_reply hdr{};
    memcpy(hdr.mime, req.mime, sizeof(hdr.mime));
    hdr.request_id = req.request_id;
    hdr.nbytes     = (uint32_t)bytes.size();
    auto type      = kind == XWM_SOURCE_DND       ? XWM_MSG_DND_DATA
                     : kind == XWM_SOURCE_PRIMARY ? XWM_MSG_PSEL_DATA
                                                  : XWM_MSG_SEL_DATA;
    viewer_enqueue(v,
                   build_msg2(type, &hdr, xwm_reply_size(v->version), bytes.data(), bytes.size()));
}

static void start_read(viewer_conn *v, xwm_source_kind kind, const xwm_sel_request &req,
                       unsigned queued);

static void finish_read(pending_read *pr, bool success)
{
    // Unlink before sending. A full outbound queue can disconnect the
    // viewer and cancel all its other reads inside viewer_enqueue.
    auto *v     = pr->viewer;
    auto &reads = v->sess->pending_reads;
    reads.erase(std::find(reads.begin(), reads.end(), pr));
    if (pr->source) wl_event_source_remove(pr->source);
    if (pr->timer) wl_event_source_remove(pr->timer);
    close(pr->fd);
    if (!success) pr->data.clear();
    send_source_data(v, pr->kind, pr->req, pr->data);
    if (pr->queued && !v->dead) {
        if (success)
            start_read(v, pr->kind, pr->req, pr->queued - 1);
        else
            for (unsigned i = 0; i < pr->queued; ++i) send_source_data(v, pr->kind, pr->req, {});
    }
    delete pr;
}

static int on_pipe_readable(int fd, uint32_t mask, void *data)
{
    auto *pr = static_cast<pending_read *>(data);
    if (mask & WL_EVENT_ERROR)
        finish_read(pr, false);
    else if (xwm_source_done(fd, pr->data, pr->viewer->version))
        finish_read(pr, true);
    return 0;
}

static int read_timeout(void *data)
{
    finish_read(static_cast<pending_read *>(data), false);
    return 0;
}

static void start_read(viewer_conn *v, xwm_source_kind kind, const xwm_sel_request &req,
                       unsigned queued)
{
    auto *state  = v->sess->state;
    auto *source = kind == XWM_SOURCE_DND       ? state->dnd_source
                   : kind == XWM_SOURCE_PRIMARY ? state->psel_source
                                                : state->sel_source;
    int   fds[2];
    if (!v->is_primary || !source || v->sess->pending_reads.size() >= MAX_PENDING_READS ||
        pipe2(fds, O_CLOEXEC) < 0) {
        for (unsigned i = 0; i <= queued; ++i) send_source_data(v, kind, req, {});
        return;
    }
    auto *pr   = new pending_read{};
    pr->viewer = v;
    pr->req    = req;
    pr->kind   = kind;
    pr->queued = queued;
    pr->fd     = fds[0];
    v->sess->pending_reads.push_back(pr);
    auto *loop = wl_display_get_event_loop(state->display);
    pr->source = wl_event_loop_add_fd(loop, pr->fd, WL_EVENT_READABLE, on_pipe_readable, pr);
    pr->timer  = wl_event_loop_add_timer(loop, read_timeout, pr);
    if (fcntl(pr->fd, F_SETFL, O_NONBLOCK) < 0 || !pr->source || !pr->timer ||
        wl_event_source_timer_update(pr->timer, XWM_SOURCE_TIMEOUT_MS) < 0) {
        close(fds[1]);
        finish_read(pr, false);
        return;
    }
    if (kind == XWM_SOURCE_PRIMARY)
        zwp_primary_selection_source_v1_send_send(source, req.mime, fds[1]);
    else
        wl_data_source_send_send(source, req.mime, fds[1]);
    close(fds[1]);
}

void begin_source_read(viewer_conn *v, xwm_source_kind kind, const xwm_sel_request &req)
{
    if (!req.request_id) {
        for (auto *pr : v->sess->pending_reads) {
            if (pr->viewer == v && pr->kind == kind && !strcmp(pr->req.mime, req.mime)) {
                if (++pr->queued >= 64) finish_read(pr, false);
                return;
            }
        }
    }
    start_read(v, kind, req, 0);
}

void cancel_source_reads(viewer_conn *v, xwm_source_kind kind)
{
    auto &reads = v->sess->pending_reads;
    for (;;) {
        auto it = std::find_if(reads.begin(), reads.end(), [&](const pending_read *pr) {
            return pr->viewer == v && pr->kind == kind;
        });
        if (it == reads.end()) return;
        finish_read(*it, false);
    }
}

void cancel_viewer_transfers(viewer_conn *v)
{
    if (v->fetch_timer) {
        wl_event_source_remove(v->fetch_timer);
        v->fetch_timer = nullptr;
    }
    if (v->dead)
        v->fetches.clear();
    else {
        v->fetches.cancel(XWM_MSG_SEL_FETCHED);
        v->fetches.cancel(XWM_MSG_PSEL_FETCHED);
    }
    for (auto kind : {XWM_SOURCE_SELECTION, XWM_SOURCE_PRIMARY, XWM_SOURCE_DND})
        cancel_source_reads(v, kind);
}

// ---------------------------------------------------------------------------
// Clipboard / DnD senders
// ---------------------------------------------------------------------------

// The primary viewer, if it can be sent messages about this selection.
static viewer_conn *selection_viewer(struct xwm_state *state, xwm_sel_kind kind)
{
    if (!state->session) return nullptr;
    viewer_conn *v = primary_viewer(state->session);
    if (v && kind == XWM_SEL_PRIMARY && v->version < 14) return nullptr;
    return v;
}

void session_send_sel_offer(struct xwm_state *state, xwm_sel_kind kind, const uint8_t *payload,
                            uint32_t len)
{
    if (viewer_conn *v = selection_viewer(state, kind)) {
        cancel_source_reads(v, kind == XWM_SEL_PRIMARY ? XWM_SOURCE_PRIMARY : XWM_SOURCE_SELECTION);
        viewer_send(v, kind == XWM_SEL_PRIMARY ? XWM_MSG_PSEL_OFFER : XWM_MSG_SEL_OFFER, payload,
                    len);
    }
}

void session_send_sel_clear(struct xwm_state *state, xwm_sel_kind kind)
{
    if (viewer_conn *v = selection_viewer(state, kind)) {
        cancel_source_reads(v, kind == XWM_SEL_PRIMARY ? XWM_SOURCE_PRIMARY : XWM_SOURCE_SELECTION);
        viewer_send(v, kind == XWM_SEL_PRIMARY ? XWM_MSG_PSEL_CLEAR : XWM_MSG_SEL_CLEAR, nullptr,
                    0);
    }
}

static int expire_fetches(void *data)
{
    auto *v = static_cast<viewer_conn *>(data);
    v->fetches.expire();
    if (v->fetches.waiting()) wl_event_source_timer_update(v->fetch_timer, 250);
    return 0;
}

static void send_fetch(viewer_conn *v, xwm_sel_kind kind, const xwm_sel_request &req)
{
    viewer_send(v, kind == XWM_SEL_PRIMARY ? XWM_MSG_PSEL_FETCH : XWM_MSG_SEL_FETCH, &req,
                xwm_request_size(v->version));
}

void session_send_sel_fetch(xwm_state *state, xwm_sel_kind kind, const char *mime, int fd)
{
    viewer_conn *v = selection_viewer(state, kind);
    if (!v) {
        close(fd);
        return;
    }
    if (!v->fetch_timer)
        v->fetch_timer =
            wl_event_loop_add_timer(wl_display_get_event_loop(state->display), expire_fetches, v);
    if (!v->fetch_timer ||
        (!v->fetches.waiting() && wl_event_source_timer_update(v->fetch_timer, 250) < 0)) {
        close(fd);
        return;
    }
    auto            reply = kind == XWM_SEL_PRIMARY ? XWM_MSG_PSEL_FETCHED : XWM_MSG_SEL_FETCHED;
    xwm_sel_request req{};
    if (v->fetches.add(v->version, reply, mime, fd, req)) send_fetch(v, kind, req);
}

void receive_fetch(viewer_conn *v, xwm_sel_kind kind, const uint8_t *data, size_t size)
{
    xwm_sel_reply hdr{};
    if (!xwm_read_reply(v->version, data, size, hdr)) return;
    auto reply = kind == XWM_SEL_PRIMARY ? XWM_MSG_PSEL_FETCHED : XWM_MSG_SEL_FETCHED;
    bool next;
    int  fd = v->fetches.take(reply, hdr, next);
    if (fd >= 0)
        data_device_write(v->sess->state, fd, data + xwm_reply_size(v->version), hdr.nbytes);
    if (next) {
        xwm_sel_request req{};
        memcpy(req.mime, hdr.mime, sizeof(req.mime));
        send_fetch(v, kind, req);
    }
}

void session_send_dnd_start(struct xwm_state *state, const std::vector<uint8_t> &payload)
{
    auto *sess = state->session;
    if (!sess) return;
    if (auto *v = primary_viewer(sess)) cancel_source_reads(v, XWM_SOURCE_DND);
    send_to_primary(sess, XWM_MSG_DND_START, payload.data(), (uint32_t)payload.size());
}

void session_send_dnd_cancel(struct xwm_state *state)
{
    auto *sess = state->session;
    if (!sess) return;
    if (auto *v = primary_viewer(sess)) cancel_source_reads(v, XWM_SOURCE_DND);
    send_to_primary(sess, XWM_MSG_DND_CANCEL, nullptr, 0);
}
