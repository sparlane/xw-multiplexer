#include "data_device.hpp"
#include "seat.hpp"
#include "state.hpp"
#include "session.hpp"
#include <wayland-server.h>
#include <algorithm>
#include <iostream>
#include <vector>
#include <string>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Per-instance structures
// ---------------------------------------------------------------------------

struct xwm_data_source {
    struct wl_resource      *resource;
    struct xwm_state        *state;
    std::vector<std::string> mimes;
    uint32_t                 actions = 0; // DND_ACTION_* bitfield
    bool                     is_drag = false;
};

struct xwm_data_device {
    struct wl_resource *resource;
    struct wl_client   *client;
    struct xwm_state   *state;
    struct wl_list      link; // in state->data_devices
};

// ---------------------------------------------------------------------------
// Helper: build a MIME-list XWM payload (xwm_sel_offer_hdr + null-term strings)
// ---------------------------------------------------------------------------
static std::vector<uint8_t> build_sel_offer_payload(const std::vector<std::string> &mimes)
{
    uint32_t             count = (uint32_t)mimes.size();
    std::vector<uint8_t> out(sizeof(xwm_sel_offer_hdr));
    memcpy(out.data(), &count, sizeof(count));
    for (auto &m : mimes) {
        out.insert(out.end(), (const uint8_t *)m.data(), (const uint8_t *)m.data() + m.size());
        out.push_back(0);
    }
    return out;
}

// ---------------------------------------------------------------------------
// wl_data_source implementation
// ---------------------------------------------------------------------------
static void ds_offer(wl_client *, wl_resource *res, const char *mime)
{
    auto *src = (xwm_data_source *)wl_resource_get_user_data(res);
    if (src) src->mimes.emplace_back(mime);
}

static void ds_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void ds_set_actions(wl_client *, wl_resource *res, uint32_t actions)
{
    auto *src = (xwm_data_source *)wl_resource_get_user_data(res);
    if (src) src->actions = actions;
}

static const struct wl_data_source_interface data_source_impl = {
    .offer       = ds_offer,
    .destroy     = ds_destroy,
    .set_actions = ds_set_actions,
};

static void data_source_resource_destroy(struct wl_resource *res)
{
    auto *src = (xwm_data_source *)wl_resource_get_user_data(res);
    if (!src) return;
    struct xwm_state *state = src->state;
    // Clear global references
    if (state->sel_source == res) {
        state->sel_source = nullptr;
        session_send_sel_clear(state, XWM_SEL_CLIPBOARD);
    }
    if (state->dnd_source == res) {
        state->dnd_source = nullptr;
        // Notify viewer the drag was cancelled
        session_send_dnd_cancel(state);
    }
    delete src;
}

// ---------------------------------------------------------------------------
// wl_data_offer implementation  (server-created, pushed to client for incoming sel)
// ---------------------------------------------------------------------------
static void offer_accept(wl_client *, wl_resource *, uint32_t, const char *) {}

static void offer_receive(wl_client *, wl_resource *res, const char *mime_type, int32_t fd)
{
    auto *state = (struct xwm_state *)wl_resource_get_user_data(res);
    if (!state) {
        close(fd);
        return;
    }

    // Verify the MIME type is in the incoming selection
    bool found = false;
    for (auto &m : state->incoming_mimes)
        if (m == mime_type) {
            found = true;
            break;
        }
    if (!found) {
        close(fd);
        return;
    }

    data_device_request_incoming(state, XWM_SEL_CLIPBOARD, mime_type, fd);
}

void data_device_request_incoming(struct xwm_state *state, xwm_sel_kind kind, const char *mime,
                                  int fd)
{
    // Ask the primary viewer for the data; the app waits on its pipe.  With
    // no viewer to ask, close the pipe now so the app sees EOF.
    uint64_t viewer_id = session_send_sel_fetch(state, kind, mime);
    if (viewer_id == 0) {
        close(fd);
        return;
    }
    state->incoming_pending.push_back({fd, std::string(mime), viewer_id, kind});
}

static void offer_finish(wl_client *, wl_resource *) {}
static void offer_set_actions(wl_client *, wl_resource *, uint32_t, uint32_t) {}

static void offer_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static const struct wl_data_offer_interface data_offer_impl = {
    .accept      = offer_accept,
    .receive     = offer_receive,
    .destroy     = offer_destroy,
    .finish      = offer_finish,
    .set_actions = offer_set_actions,
};

// Tell a data device about the real compositor's selection (none: cleared).
static void send_incoming_selection(xwm_data_device *dd)
{
    struct xwm_state *state = dd->state;
    if (state->incoming_mimes.empty()) {
        wl_data_device_send_selection(dd->resource, nullptr);
        return;
    }
    // A server-created offer (id 0), announced, then its MIME types, then
    // made the selection.
    auto *offer_res = wl_resource_create(dd->client, &wl_data_offer_interface,
                                         wl_resource_get_version(dd->resource), 0);
    if (!offer_res) return;
    wl_resource_set_implementation(offer_res, &data_offer_impl, state, nullptr);
    wl_data_device_send_data_offer(dd->resource, offer_res);
    for (auto &m : state->incoming_mimes) wl_data_offer_send_offer(offer_res, m.c_str());
    wl_data_device_send_selection(dd->resource, offer_res);
}

// ---------------------------------------------------------------------------
// wl_data_device implementation
// ---------------------------------------------------------------------------
static void dd_start_drag(wl_client *client, wl_resource *, wl_resource             *source_res,
                          wl_resource * /*origin*/, wl_resource * /*icon*/, uint32_t serial)
{
    if (!source_res) return;
    auto *src = (xwm_data_source *)wl_resource_get_user_data(source_res);
    if (!src) return;

    struct xwm_state *state = src->state;
    // A drag starts from a held button press; otherwise it's refused.
    if (!seat_grab_serial_ok(state, client, serial)) {
        wl_data_source_send_cancelled(source_res);
        return;
    }
    src->is_drag      = true;
    state->dnd_source = source_res;

    // Forward to viewer: DND_START with MIME list + actions
    auto              payload = build_sel_offer_payload(src->mimes);
    xwm_dnd_start_hdr dh{};
    dh.num_mimes = (uint32_t)src->mimes.size();
    dh.actions   = src->actions;
    std::vector<uint8_t> out(sizeof(dh));
    memcpy(out.data(), &dh, sizeof(dh));
    // Append MIME strings from build_sel_offer_payload output (skip its 4-byte count)
    if (payload.size() > sizeof(xwm_sel_offer_hdr))
        out.insert(out.end(), payload.begin() + sizeof(xwm_sel_offer_hdr), payload.end());
    session_send_dnd_start(state, out);
}

static void dd_set_selection(wl_client *client, wl_resource *device_res, wl_resource *source_res,
                             uint32_t serial)
{
    auto *dd = (xwm_data_device *)wl_resource_get_user_data(device_res);
    if (!dd) return;
    struct xwm_state *state = dd->state;
    // Only the keyboard-focused client, or one using the serial of a recent
    // input event it was sent: a background app can't take the clipboard.
    bool focused = state->keyboard_focus && wl_resource_get_client(state->keyboard_focus) == client;
    if (!focused && !seat_input_serial_ok(state, client, serial)) {
        if (source_res) wl_data_source_send_cancelled(source_res);
        return;
    }

    // The source it replaces is cancelled (its app no longer owns the clipboard).
    if (state->sel_source && state->sel_source != source_res)
        wl_data_source_send_cancelled(state->sel_source);
    state->sel_source = source_res;

    if (!source_res) {
        // App cleared the clipboard
        session_send_sel_clear(state, XWM_SEL_CLIPBOARD);
        return;
    }

    auto *src = (xwm_data_source *)wl_resource_get_user_data(source_res);
    if (!src) return;

    // Broadcast the new selection MIME types to the primary viewer
    auto payload = build_sel_offer_payload(src->mimes);
    session_send_sel_offer(state, XWM_SEL_CLIPBOARD, payload.data(), (uint32_t)payload.size());
}

static void dd_release(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void data_device_resource_destroy(struct wl_resource *res)
{
    auto *dd = (xwm_data_device *)wl_resource_get_user_data(res);
    if (!dd) return;
    wl_list_remove(&dd->link);
    delete dd;
}

static const struct wl_data_device_interface data_device_impl = {
    .start_drag    = dd_start_drag,
    .set_selection = dd_set_selection,
    .release       = dd_release,
};

// ---------------------------------------------------------------------------
// wl_data_device_manager implementation
// ---------------------------------------------------------------------------
static void ddm_create_data_source(wl_client *client, wl_resource *mgr_res, uint32_t id)
{
    auto    *state = (struct xwm_state *)wl_resource_get_user_data(mgr_res);
    uint32_t v     = std::min((uint32_t)wl_resource_get_version(mgr_res), 3U);
    auto    *r     = wl_resource_create(client, &wl_data_source_interface, v, id);
    if (!r) return;

    auto *src     = new xwm_data_source{};
    src->resource = r;
    src->state    = state;
    wl_resource_set_implementation(r, &data_source_impl, src, data_source_resource_destroy);
}

static void ddm_get_data_device(wl_client *client, wl_resource *mgr_res, uint32_t id,
                                wl_resource * /*seat*/)
{
    auto    *state = (struct xwm_state *)wl_resource_get_user_data(mgr_res);
    uint32_t v     = std::min((uint32_t)wl_resource_get_version(mgr_res), 3U);
    auto    *r     = wl_resource_create(client, &wl_data_device_interface, v, id);
    if (!r) return;

    auto *dd     = new xwm_data_device{};
    dd->resource = r;
    dd->client   = client;
    dd->state    = state;
    wl_list_insert(&state->data_devices, &dd->link);

    wl_resource_set_implementation(r, &data_device_impl, dd, data_device_resource_destroy);
    // Only the keyboard-focused client is told about the selection (as the
    // protocol says, before it gets focus, or while it has it).  An app that
    // hasn't got focus yet hears of it when it does: telling one that is
    // still starting up crashes some (GTK 4.18 asserts in gdk_display_open).
    if (state->has_incoming_sel && seat_has_keyboard_focus(state, client))
        send_incoming_selection(dd);
}

static const struct wl_data_device_manager_interface ddm_impl = {
    .create_data_source = ddm_create_data_source,
    .get_data_device    = ddm_get_data_device,
};

static void ddm_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    uint32_t v     = std::min(version, 3U);
    auto    *state = (struct xwm_state *)data;
    auto    *res   = wl_resource_create(client, &wl_data_device_manager_interface, v, id);
    if (!res) return;
    wl_resource_set_implementation(res, &ddm_impl, state, nullptr);
}

void data_device_global_create(struct xwm_state *state)
{
    wl_list_init(&state->data_devices);
    wl_global_create(state->display, &wl_data_device_manager_interface, 3, state, ddm_bind);
}

// ---------------------------------------------------------------------------
// Called from session.cpp when the viewer reports the real compositor has a
// new selection.  The keyboard-focused client's data devices get a new
// wl_data_offer and the selection event; other clients get it with focus.
// ---------------------------------------------------------------------------
void data_device_set_incoming_selection(struct xwm_state               *state,
                                        const std::vector<std::string> &mimes)
{
    state->incoming_mimes   = mimes;
    state->has_incoming_sel = !mimes.empty();

    xwm_data_device *dd;
    wl_list_for_each(dd, &state->data_devices, link)
    {
        if (seat_has_keyboard_focus(state, dd->client)) send_incoming_selection(dd);
    }
}

void data_device_focus_client(struct xwm_state *state, struct wl_client *client)
{
    xwm_data_device *dd;
    wl_list_for_each(dd, &state->data_devices, link)
    {
        if (dd->client == client) send_incoming_selection(dd);
    }
}

// ---------------------------------------------------------------------------
// Incoming clipboard delivery: data from the viewer is written into the app's
// pipe without blocking.  Whatever doesn't fit is written as the pipe drains
// (WL_EVENT_WRITABLE), so an app that never reads can't stall the server.
// ---------------------------------------------------------------------------

// Cap on clipboard bytes waiting to be written into apps' pipes; a delivery
// that would exceed it is dropped (the app sees EOF).
static constexpr size_t MAX_INCOMING_WRITER_BYTES = (size_t)64 * 1024 * 1024;

struct xwm_incoming_writer {
    struct xwm_state       *state;
    int                     fd;
    std::vector<uint8_t>    data;
    size_t                  off;
    struct wl_event_source *source;
};

static void writer_free(xwm_incoming_writer *w)
{
    auto *state = w->state;
    if (w->source) wl_event_source_remove(w->source);
    close(w->fd);
    state->incoming_writer_bytes -= w->data.size();
    auto &vec = state->incoming_writers;
    vec.erase(std::remove(vec.begin(), vec.end(), w), vec.end());
    delete w;
}

// Write as much as the pipe accepts.  Returns true when finished (all data
// written or the app closed its end).
static bool writer_pump(xwm_incoming_writer *w)
{
    while (w->off < w->data.size()) {
        ssize_t n = write(w->fd, w->data.data() + w->off, w->data.size() - w->off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return false;
            return true; // EPIPE etc.: app gave up
        }
        w->off += (size_t)n;
    }
    return true;
}

static int on_writer_writable(int /*fd*/, uint32_t mask, void *data)
{
    auto *w = (xwm_incoming_writer *)data;
    if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) || writer_pump(w)) writer_free(w);
    return 0;
}

static void start_incoming_write(struct xwm_state *state, int fd, const uint8_t *data,
                                 uint32_t nbytes)
{
    if (nbytes == 0) {
        close(fd);
        return;
    }

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        close(fd);
        return;
    }

    // Fast path: small payloads usually fit in the pipe buffer.
    size_t off = 0;
    while (off < nbytes) {
        ssize_t n = write(fd, data + off, nbytes - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close(fd);
            return;
        }
        off += (size_t)n;
    }
    if (off == nbytes) {
        close(fd);
        return;
    }

    size_t rest = nbytes - off;
    if (state->incoming_writer_bytes + rest > MAX_INCOMING_WRITER_BYTES) {
        fprintf(stderr, "data_device: clipboard backlog limit reached, "
                        "truncating paste\n");
        close(fd);
        return;
    }

    auto *w  = new xwm_incoming_writer{};
    w->state = state;
    w->fd    = fd;
    w->data.assign(data + off, data + nbytes);
    w->off    = 0;
    w->source = wl_event_loop_add_fd(wl_display_get_event_loop(state->display), fd,
                                     WL_EVENT_WRITABLE, on_writer_writable, w);
    if (!w->source) {
        close(fd);
        delete w;
        return;
    }
    state->incoming_writer_bytes += w->data.size();
    state->incoming_writers.push_back(w);
}

// ---------------------------------------------------------------------------
// Called from session.cpp when SEL_FETCHED arrives: deliver the data to the
// app that called wl_data_offer.receive().
// ---------------------------------------------------------------------------
void data_device_deliver_incoming_fetch(struct xwm_state *state, uint64_t viewer_id,
                                        xwm_sel_kind kind, const char *mime, const uint8_t *data,
                                        uint32_t nbytes)
{
    for (auto it = state->incoming_pending.begin(); it != state->incoming_pending.end(); ++it) {
        if (it->viewer_id == viewer_id && it->kind == kind && it->mime == mime) {
            int fd = it->fd;
            state->incoming_pending.erase(it);
            start_incoming_write(state, fd, data, nbytes);
            return;
        }
    }
    // No matching request from this viewer — discard
}

void data_device_cancel_fetches_for_viewer(struct xwm_state *state, uint64_t viewer_id)
{
    auto &v = state->incoming_pending;
    for (auto it = v.begin(); it != v.end();) {
        if (it->viewer_id == viewer_id) {
            close(it->fd);
            it = v.erase(it);
        } else {
            ++it;
        }
    }
}

void data_device_destroy(struct xwm_state *state)
{
    while (!state->incoming_writers.empty()) writer_free(state->incoming_writers.back());
    for (auto &p : state->incoming_pending) close(p.fd);
    state->incoming_pending.clear();
}
