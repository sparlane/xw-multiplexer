#include "session.hpp"
#include "../common/log.hpp"
#include "session_impl.hpp"
#include "state.hpp"
#include "compositor.hpp"
#include "seat.hpp"
#include "xdg_shell.hpp"
#include "decoration.hpp"
#include "data_device.hpp"
#include "primary_selection.hpp"
#include "output.hpp"
#include "runner.hpp"
#include "../common/wire.hpp"
#include "../common/frame_codec.hpp"
#include "../xdg-shell-server.h"
#include <wayland-server.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <time.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdint.h>

#include <vector>
#include <memory>
#include <string>
#include <algorithm>
#include <iostream>

// ---------------------------------------------------------------------------
// Limits
// ---------------------------------------------------------------------------

// Largest viewer→server payload we accept (clipboard data is the big one).
static constexpr uint32_t MAX_INBOUND_PAYLOAD = 16 * 1024 * 1024; // 16 MiB
static_assert(sizeof(xwm_sel_data_hdr) + XWM_MAX_SEL_DATA_BYTES <= MAX_INBOUND_PAYLOAD,
              "a full SEL_FETCHED must be accepted");

// Cap on partially received inbound data summed over all viewers.  A viewer
// whose incomplete message pushes the total past this is disconnected.
static constexpr size_t MAX_INBOUND_TOTAL = (size_t)64 * 1024 * 1024; // 64 MiB

// Largest keymap a viewer may send (real ones are ~60 KiB).
static constexpr uint32_t MAX_KEYMAP_BYTES = 256 * 1024;
// Keymaps are compiled on the event loop (~1 ms for a real one, ~4 ms for a
// worst-case 256 KiB one): at most one compile per viewer per this interval;
// a burst is collapsed to its latest keymap, compiled when the interval ends.
static constexpr int KEYMAP_MIN_INTERVAL_MS = 100;

// SEL_INCOMING sanity limits.
static constexpr uint32_t MAX_SEL_MIMES       = 64;
static constexpr size_t   MAX_SEL_OFFER_BYTES = (size_t)64 * 1024;

static int on_viewer_accept(int fd, uint32_t mask, void *data);
static int on_viewer_event(int fd, uint32_t mask, void *data);

// ---------------------------------------------------------------------------
// Viewer lookup helpers
// ---------------------------------------------------------------------------
viewer_conn *primary_viewer(xwm_session *sess)
{
    for (auto *v : sess->viewers)
        if (!v->dead && v->is_primary) return v;
    return nullptr;
}

viewer_conn *viewer_by_id(xwm_session *sess, uint64_t id)
{
    for (auto *v : sess->viewers)
        if (!v->dead && v->id == id) return v;
    return nullptr;
}

xwm_surface_data *find_surface(xwm_state *state, uint32_t id)
{
    return compositor_surface(state, id);
}

// ---------------------------------------------------------------------------
// The session's output and keymap follow the primary viewer.  Called whenever
// the primary viewer changes or reports something new.  A primary viewer that
// hasn't reported anything leaves the current settings alone.
// ---------------------------------------------------------------------------
// Apps are offered the primary viewer's real selections: when it changes,
// the new one's (or none, with no viewer left).
static void set_incoming(xwm_state *state, xwm_sel_kind kind, const std::vector<std::string> &mimes)
{
    if (kind == XWM_SEL_PRIMARY)
        primary_selection_set_incoming(state, mimes);
    else
        data_device_set_incoming_selection(state, mimes);
}

static void apply_primary_selections(xwm_session *sess)
{
    viewer_conn   *v  = primary_viewer(sess);
    const uint64_t id = v ? v->id : 0;
    if (id == sess->sel_viewer_id) return;
    sess->sel_viewer_id = id;
    xwm_state *state    = sess->state;
    for (xwm_sel_kind kind : {XWM_SEL_CLIPBOARD, XWM_SEL_PRIMARY}) {
        static const std::vector<std::string> none;
        const auto                           &mimes = v ? v->sel_mimes[kind] : none;
        const auto                           &now =
            kind == XWM_SEL_PRIMARY ? state->incoming_primary_mimes : state->incoming_mimes;
        if (mimes != now) set_incoming(state, kind, mimes);
    }
}

static void apply_primary_env(xwm_session *sess)
{
    apply_primary_selections(sess);
    viewer_conn *v = primary_viewer(sess);
    if (!v) return;
    if (v->has_output && output_update(sess->state, v->output))
        xdg_shell_output_changed(sess->state);
    if (v->has_keymap) seat_set_keymap(sess->state, v->keymap, v->repeat_rate, v->repeat_delay);
    const bool ssd = v->version >= 22 && (v->features & XWM_VIEWER_FEATURE_SSD);
    if (ssd != sess->state->ssd_available) {
        XWM_LOG_INFO << "session: server-side decorations " << (ssd ? "available" : "unavailable")
                     << std::endl;
        sess->state->ssd_available = ssd;
        decoration_update(sess->state);
    }
}

// Restore the incoming viewer's modifiers under its own keymap. For a
// keyboard takeover, send them with the target's enter before the first key.
static void restore_modifiers(viewer_conn *v, uint32_t surface_id = 0)
{
    xwm_state *state = v->sess->state;
    if (state->mods_depressed != v->mods_depressed || state->mods_latched != v->mods_latched ||
        state->mods_locked != v->mods_locked || state->mods_group != v->mods_group)
        seat_send_modifiers(state, surface_id, v->mods_depressed, v->mods_latched, v->mods_locked,
                            v->mods_group);
}

static long monotonic_ms()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

// Compile and store a keymap a viewer sent (now, not rate-limited).
static void viewer_compile_keymap(viewer_conn *v, const std::string &raw, int32_t rate,
                                  int32_t delay)
{
    v->last_keymap_compile_ms = monotonic_ms();
    v->keymap_raw             = raw;
    // Validate now, so a bad keymap never replaces this viewer's last good one.
    std::string normalized = seat_normalize_keymap(raw.c_str());
    if (normalized.empty()) {
        fprintf(stderr, "session: VIEWER_KEYMAP from fd=%d does not compile, ignored\n", v->fd);
        return;
    }
    v->keymap       = std::move(normalized);
    v->repeat_rate  = rate;
    v->repeat_delay = delay;
    v->has_keymap   = true;
    if (v->is_primary) apply_primary_env(v->sess);
}

static int on_keymap_timer(void *data)
{
    auto *v = (viewer_conn *)data;
    if (v->dead || !v->has_pending_keymap) return 0;
    v->has_pending_keymap = false;
    std::string raw       = std::move(v->keymap_pending);
    v->keymap_pending.clear();
    viewer_compile_keymap(v, raw, v->pending_rate, v->pending_delay);
    return 0;
}

static void viewer_receive_keymap(viewer_conn *v, std::string raw, int32_t rate, int32_t delay)
{
    // Same text as last time (e.g. only the repeat settings changed): no compile.
    if (v->has_keymap && !v->has_pending_keymap && raw == v->keymap_raw) {
        v->repeat_rate  = rate;
        v->repeat_delay = delay;
        if (v->is_primary) apply_primary_env(v->sess);
        return;
    }
    long wait = v->last_keymap_compile_ms + KEYMAP_MIN_INTERVAL_MS - monotonic_ms();
    if (wait <= 0 && !v->has_pending_keymap) {
        viewer_compile_keymap(v, raw, rate, delay);
        return;
    }
    // Too soon: keep only the latest and compile it when the interval ends.
    v->keymap_pending     = std::move(raw);
    v->pending_rate       = rate;
    v->pending_delay      = delay;
    v->has_pending_keymap = true;
    if (!v->keymap_timer)
        v->keymap_timer = wl_event_loop_add_timer(
            wl_display_get_event_loop(v->sess->state->display), on_keymap_timer, v);
    if (v->keymap_timer) wl_event_source_timer_update(v->keymap_timer, (int)std::max(wait, 1L));
}

// ---------------------------------------------------------------------------
// Disconnect: closes the socket and frees buffers.  The viewer_conn object
// stays in sess->viewers (marked dead) until reap_dead_viewers() runs from a
// context where no callback can still hold a pointer to it.
// ---------------------------------------------------------------------------
void viewer_disconnect(viewer_conn *v)
{
    if (v->dead) return;
    xwm_session *sess        = v->sess;
    bool         was_primary = v->is_primary;
    XWM_LOG_INFO << "session: viewer disconnected fd=" << v->fd
                 << (was_primary ? " (was primary)" : "") << std::endl;
    if (v->source) {
        wl_event_source_remove(v->source);
        v->source = nullptr;
    }
    close(v->fd);
    v->fd         = -1;
    v->dead       = true;
    v->is_primary = false;
    v->outq.clear();
    v->out_bytes = 0;
    v->surfaces.clear();
    if (v->keymap_timer) {
        wl_event_source_remove(v->keymap_timer);
        v->keymap_timer = nullptr;
    }
    std::vector<uint8_t>().swap(v->inbuf);

    // Apps waiting on clipboard data from this viewer get EOF.
    data_device_cancel_fetches_for_viewer(sess->state, v->id);

    // If this was the primary, promote the first surviving viewer
    if (was_primary) {
        seat_release_all(sess->state);
        for (auto *other : sess->viewers) {
            if (viewer_live(other)) {
                other->is_primary = true;
                XWM_LOG_INFO << "session: promoted fd=" << other->fd << " to primary\n";
                apply_primary_env(sess);
                restore_modifiers(other);
                xdg_shell_primary_changed(sess->state);
                break;
            }
        }
        apply_primary_selections(sess); // none left: no selections
    }
}

void reap_dead_viewers(xwm_session *sess)
{
    auto &vs = sess->viewers;
    vs.erase(std::remove_if(vs.begin(), vs.end(),
                            [](viewer_conn *v) {
                                if (!v->dead) return false;
                                delete v;
                                return true;
                            }),
             vs.end());
}

// ---------------------------------------------------------------------------
// Outbound queue
// ---------------------------------------------------------------------------
void viewer_set_want_write(viewer_conn *v, bool want)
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
                std::shared_ptr<const std::vector<uint8_t>> done = m.job->msg;
                m.job.reset();
                if (!done) {
                    // Too big for the wire: dropped.  Its damage was taken
                    // from the viewer's dirty region, so the next frame for
                    // this surface must be a full one.
                    auto vs = v->surfaces.find(m.frame_surface);
                    if (vs != v->surfaces.end()) vs->second.full = true;
                    v->outq.pop_front();
                    continue;
                }
                m.buf = std::move(done);
            }
            v->out_bytes += m.buf->size();
            // Same rule as viewer_enqueue: one message may exceed the limit,
            // a backlog behind it may not.
            if (v->out_bytes > v->sess->outbound_limit && v->outq.size() > 1) {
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

std::shared_ptr<const std::vector<uint8_t>> build_msg(xwm_msg_type type, const void *payload,
                                                      uint32_t len)
{
    auto           buf = std::make_shared<std::vector<uint8_t>>(sizeof(xwm_msg_header) + len);
    xwm_msg_header hdr{(uint32_t)type, len};
    memcpy(buf->data(), &hdr, sizeof(hdr));
    if (len > 0) memcpy(buf->data() + sizeof(hdr), payload, len);
    return buf;
}

// Build a message whose payload is `head` followed by `tail` without an
// intermediate copy.
std::shared_ptr<const std::vector<uint8_t>>
build_msg2(xwm_msg_type type, const void *head, size_t head_len, const void *tail, size_t tail_len)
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
void viewer_enqueue(viewer_conn *v, std::shared_ptr<const std::vector<uint8_t>> buf,
                    uint64_t coalesce_key)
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

void viewers_broadcast(xwm_session *sess, const std::shared_ptr<const std::vector<uint8_t>> &buf,
                       uint64_t coalesce_key)
{
    if (!buf) return;
    // Index loop: viewer_enqueue may disconnect (but never erases) viewers.
    for (size_t i = 0; i < sess->viewers.size(); ++i)
        if (viewer_live(sess->viewers[i])) viewer_enqueue(sess->viewers[i], buf, coalesce_key);
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static void handle_surface_configure(xwm_state *state, const viewer_conn *v,
                                     const xwm_surface_configure *msg)
{
    std::vector<uint32_t> states;
    if (v->version >= 18) {
        for (uint32_t s = 1; s < 32; ++s)
            if (msg->state & xwm_configure_state_bit(s)) states.push_back(s);
    } else if (msg->state != 0) {
        states.push_back(msg->state);
    }
    xdg_shell_handle_surface_configure(state, msg->surface_id, msg->width, msg->height, states);
}

static void send_hello(viewer_conn *v, const char *session_name)
{
    xwm_hello hello{};
    hello.version     = XWM_PROTOCOL_VERSION;
    hello.min_version = XWM_PROTOCOL_MIN_VERSION;
    strncpy(hello.session_name, session_name, sizeof(hello.session_name) - 1);
    viewer_send(v, XWM_MSG_HELLO, &hello, sizeof(hello));
}

std::vector<uint8_t> input_region_payload(const xwm_surface_data *surf)
{
    xwm_surface_input_region hdr{};
    hdr.surface_id = surf->id;
    hdr.flags      = surf->viewer_input_infinite ? XWM_INPUT_REGION_ALL : 0;
    hdr.num_rects  = surf->viewer_input_infinite ? 0 : (uint32_t)surf->viewer_input.size();
    std::vector<uint8_t> p(sizeof(hdr) + hdr.num_rects * sizeof(xwm_region_rect));
    memcpy(p.data(), &hdr, sizeof(hdr));
    if (hdr.num_rects)
        memcpy(p.data() + sizeof(hdr), surf->viewer_input.data(),
               hdr.num_rects * sizeof(xwm_region_rect));
    return p;
}

// Window-management requests go to the primary viewer only.
void send_to_primary(xwm_session *sess, xwm_msg_type type, const void *payload, uint32_t len)
{
    if (viewer_conn *v = primary_viewer(sess)) viewer_send(v, type, payload, len);
}

static void send_surface_snapshot(viewer_conn *v, xwm_surface_data *surf)
{
    if (surf->snapshot.empty()) return;

    // Cursor surfaces are sent as XWM_MSG_CURSOR, not as regular surfaces
    if (surf->role == XWM_SURFACE_ROLE_CURSOR) {
        xwm_cursor hdr{};
        hdr.hotspot_x = surf->state->cursor_hotspot_x;
        hdr.hotspot_y = surf->state->cursor_hotspot_y;
        hdr.width     = (uint32_t)surf->snapshot_width;
        hdr.height    = (uint32_t)surf->snapshot_height;
        hdr.scale     = (uint32_t)std::max(surf->snapshot_scale, 1);
        viewer_enqueue(v,
                       build_msg2(XWM_MSG_CURSOR, &hdr, sizeof(hdr), surf->snapshot.data(),
                                  surf->snapshot.size()),
                       CURSOR_KEY);
        return;
    }

    // XWM_MSG_SURFACE_NEW with role info
    xwm_surface_new sn{};
    sn.surface_id = surf->id;
    sn.width      = (uint32_t)surf->snapshot_width;
    sn.height     = (uint32_t)surf->snapshot_height;
    sn.format     = surf->snapshot_format;
    sn.role       = surf->role;
    sn.parent_id  = surf->popup_parent;
    int32_t px, py;
    surface_popup_viewer_pos(v->sess->state, surf, &px, &py);
    sn.popup_x = px;
    sn.popup_y = py;
    viewer_forget_surface(v, surf->id);
    viewer_send(v, XWM_MSG_SURFACE_NEW, &sn, sizeof(sn));

    // XWM_MSG_SURFACE_TITLE if not empty
    if (!surf->title.empty()) {
        xwm_surface_title st{};
        st.surface_id = sn.surface_id;
        strncpy(st.title, surf->title.c_str(), sizeof(st.title) - 1);
        viewer_send(v, XWM_MSG_SURFACE_TITLE, &st, sizeof(st));
    }

    // XWM_MSG_SURFACE_APP_ID if not empty
    if (!surf->app_id.empty()) {
        xwm_surface_app_id sa{};
        sa.surface_id = sn.surface_id;
        strncpy(sa.app_id, surf->app_id.c_str(), sizeof(sa.app_id) - 1);
        viewer_send(v, XWM_MSG_SURFACE_APP_ID, &sa, sizeof(sa));
    }

    // Its viewport, before the frame it applies to
    if (surf->snapshot_vp && v->version >= 16)
        viewer_send(v, XWM_MSG_SURFACE_VIEWPORT, &surf->snapshot_viewport,
                    sizeof(surf->snapshot_viewport));

    // Its sub-surfaces' stacking, if the app changed it
    if (v->version >= 15)
        if (auto stack = surface_stack_msg(surf)) viewer_enqueue(v, stack);

    // Not answering pings (the default is responsive)
    if (surf->role == XWM_SURFACE_ROLE_TOPLEVEL &&
        !xdg_shell_client_responsive(v->sess->state, wl_resource_get_client(surf->self))) {
        xwm_surface_responsive r{surf->id, 0};
        viewer_send(v, XWM_MSG_SURFACE_RESPONSIVE, &r, sizeof(r));
    }

    // Input region, unless it's the default (the whole surface); before the
    // frame, so its content is never shown with the default region
    if (surf->viewer_input_valid && !surf->viewer_input_infinite) {
        auto p = input_region_payload(surf);
        viewer_send(v, XWM_MSG_SURFACE_INPUT_REGION, p.data(), (uint32_t)p.size());
    }

    // Window geometry, if the app set one
    if (surf->viewer_geom_valid &&
        v->version >= (surf->role == XWM_SURFACE_ROLE_TOPLEVEL ? 19u : 23u))
        viewer_send(v, XWM_MSG_SURFACE_GEOMETRY, &surf->viewer_geom, sizeof(surf->viewer_geom));

    // Size limits, if the app set any
    const auto &lim = surf->viewer_limits;
    if (surf->viewer_limits_valid && v->version >= 20 &&
        (lim.min_width || lim.min_height || lim.max_width || lim.max_height))
        viewer_send(v, XWM_MSG_SURFACE_SIZE_LIMITS, &lim, sizeof(lim));

    // Its parent toplevel, if it has one
    if (surf->toplevel_parent && v->version >= 24) {
        xwm_surface_parent m{surf->id, surf->toplevel_parent};
        viewer_send(v, XWM_MSG_SURFACE_PARENT, &m, sizeof(m));
    }

    // Who draws its decorations, if the app has a decoration object
    if (surf->decoration_mode && v->version >= 22) {
        xwm_surface_decoration m{surf->id, surf->decoration_mode};
        viewer_send(v, XWM_MSG_SURFACE_DECORATION, &m, sizeof(m));
    }

    // XWM_MSG_FRAME (full)
    viewer_mark_frame(v, surf->id, nullptr);
}

// A viewer sees every window and the clipboard and can type into the apps:
// only processes running as the server's user may connect.  The socket is
// created 0700, but its directory may not be private, and its mode can be
// changed; the peer's credentials are checked on every connection.
static bool peer_is_us(int fd)
{
    struct ucred cred {
    };
    socklen_t len = sizeof(cred);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && len == sizeof(cred) &&
           cred.uid == geteuid();
}

// ---------------------------------------------------------------------------
// Accept callback
// ---------------------------------------------------------------------------
uint32_t session_primary_version(struct xwm_state *state)
{
    if (!state->session) return 0;
    const viewer_conn *v = primary_viewer(state->session);
    return v ? v->version : 0;
}

bool session_has_viewers(const struct xwm_state *state)
{
    if (!state->session) return false;
    for (const viewer_conn *v : state->session->viewers)
        if (viewer_live(v)) return true;
    return false;
}

static void accept_viewer(xwm_session *sess, int client_fd)
{
    if (!peer_is_us(client_fd)) {
        fprintf(stderr, "session: viewer connection from another user refused\n");
        close(client_fd);
        return;
    }
    XWM_LOG_INFO << "session: viewer connected fd=" << client_fd << std::endl;

    // Free viewers that disconnected since the last accept.  Safe here: no
    // viewer callback is on the stack.
    reap_dead_viewers(sess);

    if (sess->viewers.size() >= 32) {
        fprintf(stderr, "session: viewer limit (32) reached, rejecting fd=%d\n", client_fd);
        close(client_fd);
        return;
    }

    auto *v   = new viewer_conn{};
    v->sess   = sess;
    v->id     = sess->next_viewer_id++;
    v->fd     = client_fd;
    v->source = wl_event_loop_add_fd(wl_display_get_event_loop(sess->state->display), client_fd,
                                     WL_EVENT_READABLE, on_viewer_event, v);
    if (!v->source) {
        fprintf(stderr, "session: failed to watch viewer fd=%d\n", client_fd);
        close(client_fd);
        delete v;
        return;
    }
    sess->viewers.push_back(v);

    // The session's state follows its ATTACH_ACK (on_attach_ack), once its
    // protocol version is known.
    send_hello(v, sess->name.c_str());
}

static int on_viewer_accept(int /*fd*/, uint32_t /*mask*/, void *data)
{
    xwm_session *sess = (xwm_session *)data;

    for (;;) {
        int client_fd = accept4(sess->listen_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            break; // EAGAIN: backlog drained
        }
        accept_viewer(sess, client_fd);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// XWM_MSG_RUN: start a program in the session for a viewer
// ---------------------------------------------------------------------------
// Parse `argc` NUL-terminated strings filling `size` bytes exactly.
static bool parse_run_args(const uint8_t *p, size_t size, uint32_t argc,
                           std::vector<std::string> *out)
{
    if (argc < 1 || argc > XWM_RUN_MAX_ARGC) return false;
    size_t off = 0;
    for (uint32_t i = 0; i < argc; ++i) {
        const void *nul = memchr(p + off, '\0', size - off);
        if (!nul) return false;
        size_t len = (size_t)((const uint8_t *)nul - (p + off));
        out->emplace_back((const char *)p + off, len);
        off += len + 1;
    }
    return off == size && !(*out)[0].empty();
}

static void handle_run(viewer_conn *v, const uint8_t *data, size_t size)
{
    xwm_run_result           res{};
    std::vector<std::string> argv;
    xwm_run                  req{};
    if (size >= sizeof(req)) memcpy(&req, data, sizeof(req));
    res.token = req.token;

    if (!v->sess->state->allow_run) {
        res.error = EPERM;
    } else if (size < sizeof(req) || size > XWM_RUN_MAX_BYTES ||
               !parse_run_args(data + sizeof(req), size - sizeof(req), req.argc, &argv)) {
        res.error = EINVAL;
    } else {
        pid_t pid = 0;
        res.error = runner_spawn(v->sess->name, argv, &pid);
        if (!res.error) res.pid = (int32_t)pid;
    }

    std::string what = argv.empty() ? std::string("(rejected)") : "'" + argv[0] + "'";
    XWM_LOG_INFO << "session: fd=" << v->fd << " run " << what << ": "
                 << (res.error ? strerror(res.error) : "pid " + std::to_string(res.pid))
                 << std::endl;
    viewer_send(v, XWM_MSG_RUN_RESULT, &res, sizeof(res));
}

// ---------------------------------------------------------------------------
// Inbound message dispatch (one complete message from a viewer)
// ---------------------------------------------------------------------------
// Inbound messages, one handler each.  A message shorter than its payload
// struct is ignored (read_payload), as are messages a viewer that isn't
// primary may not send.

// The fixed-size payload T at the start of data, if the message holds one.
template <typename T> static bool read_payload(const uint8_t *data, size_t size, T *out)
{
    if (size < sizeof(T)) return false;
    memcpy(out, data, sizeof(T));
    return true;
}

// Only activity that signals intent (a key press, pointer enter, click or scroll)
// takes control. Releases and focus cleanup can arrive after a handoff.
static void claim_primary(viewer_conn *v, uint32_t keyboard_surface = 0)
{
    if (v->is_primary) return;
    xwm_session *sess = v->sess;
    XWM_LOG_INFO << "session: fd=" << v->fd << " claimed primary\n";
    for (auto *other : sess->viewers) other->is_primary = false;
    v->is_primary = true;
    seat_release_all(sess->state);
    apply_primary_env(sess);
    restore_modifiers(v, keyboard_surface);
    xdg_shell_primary_changed(sess->state);
}

static void on_attach_ack(viewer_conn *v, const uint8_t *data, size_t size)
{
    const int      fd = v->fd;
    xwm_attach_ack ack{XWM_PROTOCOL_MIN_VERSION};
    read_payload(data, size, &ack);
    uint32_t agreed =
        xwm_agree_version(XWM_PROTOCOL_MIN_VERSION, XWM_PROTOCOL_VERSION, 0, ack.version);
    if (!agreed) {
        fprintf(stderr, "session: viewer fd=%d speaks protocol %u, need %u..%u\n", fd, ack.version,
                XWM_PROTOCOL_MIN_VERSION, XWM_PROTOCOL_VERSION);
        viewer_disconnect(v);
        return;
    }
    if (v->attached) return; // a repeated ACK changes nothing
    v->version  = agreed;
    v->attached = true;
    XWM_LOG_DEBUG << "session: viewer ack fd=" << fd << " protocol " << agreed << std::endl;

    xwm_session *sess = v->sess;
    if (!primary_viewer(sess)) {
        v->is_primary = true;
        apply_primary_selections(sess);
        restore_modifiers(v);
    }
    compositor_viewer_attached(sess->state);

    // Current state of all surfaces: announced windows and the cursor
    xwm_surface_data *surf;
    wl_list_for_each(surf, &sess->state->surfaces, link)
    {
        if (!surf->snapshot.empty() && (surf->announced || surf->role == XWM_SURFACE_ROLE_CURSOR))
            send_surface_snapshot(v, surf);
    }
    if (sess->state->cursor_shape && v->version >= 13) {
        xwm_cursor_shape cs{sess->state->cursor_shape};
        viewer_enqueue(v, build_msg(XWM_MSG_CURSOR_SHAPE, &cs, sizeof(cs)), CURSOR_KEY);
    }
}

static void on_viewer_output(viewer_conn *v, const uint8_t *data, size_t size)
{
    xwm_viewer_output o;
    if (!read_payload(data, size, &o)) return;
    if (o.width < 1 || o.height < 1 || o.width > 16384 || o.height > 16384 || o.scale < 1 ||
        o.scale > (int32_t)XWM_MAX_BUFFER_SCALE || o.refresh_mhz < 0 || o.phys_width_mm < 0 ||
        o.phys_height_mm < 0) {
        fprintf(stderr, "session: ignoring invalid VIEWER_OUTPUT from fd=%d\n", v->fd);
        return;
    }
    o.make[sizeof(o.make) - 1]   = '\0';
    o.model[sizeof(o.model) - 1] = '\0';
    v->output.width              = o.width;
    v->output.height             = o.height;
    v->output.refresh_mhz        = o.refresh_mhz;
    v->output.scale              = o.scale;
    v->output.scale120           = o.scale * 120;
    xwm_viewer_output_fractional f;
    if (read_payload(data + sizeof(o), size - sizeof(o), &f) && f.scale120 >= 120 &&
        f.scale120 <= XWM_MAX_BUFFER_SCALE * 120)
        v->output.scale120 = (int32_t)f.scale120;
    v->output.phys_width_mm  = o.phys_width_mm;
    v->output.phys_height_mm = o.phys_height_mm;
    v->output.make           = o.make[0] ? o.make : "xwm";
    v->output.model          = o.model[0] ? o.model : "virtual";
    v->has_output            = true;
    if (v->is_primary) apply_primary_env(v->sess);
}

static void on_viewer_keymap(viewer_conn *v, const uint8_t *data, size_t size)
{
    xwm_session      *sess = v->sess;
    xwm_viewer_keymap kh;
    if (!read_payload(data, size, &kh)) return;
    if (kh.format == WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP) {
        // The viewer's keyboard lost its keymap: forget ours for it.
        v->has_keymap         = false;
        v->has_pending_keymap = false;
        v->keymap_raw.clear();
        if (v->is_primary)
            seat_set_keymap(sess->state, sess->state->default_keymap, kh.repeat_rate,
                            kh.repeat_delay);
        return;
    }
    const char *text  = (const char *)(data + sizeof(kh));
    size_t      avail = size - sizeof(kh);
    if (kh.format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || kh.keymap_size == 0 ||
        kh.keymap_size > avail || kh.keymap_size > MAX_KEYMAP_BYTES ||
        text[kh.keymap_size - 1] != '\0') {
        fprintf(stderr, "session: ignoring invalid VIEWER_KEYMAP from fd=%d\n", v->fd);
        return;
    }
    viewer_receive_keymap(v, std::string(text, strnlen(text, kh.keymap_size)), kh.repeat_rate,
                          kh.repeat_delay);
}

static void on_input_key(viewer_conn *v, const uint8_t *data, size_t size)
{
    xwm_input_key k;
    if (!read_payload(data, size, &k)) return;
    xwm_state *state = v->sess->state;
    if (k.surface_id && !compositor_surface(state, k.surface_id)) return;

    // A keyboard leave sends releases followed by a modifier reset. Remember
    // the reset even when another viewer has already taken over.
    if (k.key == XWM_KEY_MODIFIERS_ONLY) {
        v->mods_depressed = k.mods_depressed;
        v->mods_latched   = k.mods_latched;
        v->mods_locked    = k.mods_locked;
        v->mods_group     = k.group;
        if (v->is_primary)
            seat_send_modifiers(state, k.surface_id, k.mods_depressed, k.mods_latched,
                                k.mods_locked, k.group);
        return;
    }

    if (k.key == KEY_RESERVED || k.key > KEY_MAX) return;
    if (k.state == WL_KEYBOARD_KEY_STATE_PRESSED)
        claim_primary(v, k.surface_id);
    else if (k.state != WL_KEYBOARD_KEY_STATE_RELEASED || !v->is_primary)
        return;
    seat_send_key(state, k.surface_id, k.time_ms, k.key, k.state);
}

// Pointer coordinates from a viewer are in its image of the surface (the
// snapshot cropped to the window geometry, or a viewport's part of it):
// convert them to the app's surface coordinates.
static void to_surface(viewer_conn *v, uint32_t surface_id, wl_fixed_t *x, wl_fixed_t *y)
{
    if (xwm_surface_data *s = compositor_surface(v->sess->state, surface_id))
        surface_from_image(s, v->version >= 16, x, y);
}

static void on_input_ptr(viewer_conn *v, const uint8_t *data, size_t size)
{
    xwm_input_ptr p;
    if (!read_payload(data, size, &p)) return;
    const auto type = (xwm_ptr_event)p.event_type;
    if (type == XWM_PTR_SCROLL && size < sizeof(xwm_input_ptr) + sizeof(xwm_ptr_scroll)) return;
    xwm_state *state = v->sess->state;

    // Remember where this viewer's pointer is, primary or not.
    if (type == XWM_PTR_ENTER || type == XWM_PTR_MOTION) {
        v->ptr_inside  = true;
        v->ptr_surface = p.surface_id;
        v->ptr_x       = (wl_fixed_t)p.x;
        v->ptr_y       = (wl_fixed_t)p.y;
    } else if (type == XWM_PTR_LEAVE && p.surface_id == v->ptr_surface) {
        v->ptr_inside = false;
    }

    // A pointer enter, a button press or a scroll claims primary for
    // this viewer (the user is using it).  Motion alone doesn't (an idle
    // pointer resting in a window shouldn't steal control), nor do a
    // release or a leave, which may be stale after a switch: a stale
    // PTR_LEAVE must not un-enter the surface by reclaiming primary and
    // forwarding a spurious leave to the app.
    const bool press = type == XWM_PTR_BUTTON && p.button_state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (type == XWM_PTR_ENTER) {
        claim_primary(v);
    } else if ((press || type == XWM_PTR_AXIS || type == XWM_PTR_SCROLL) && !v->is_primary) {
        claim_primary(v);
        // The switch dropped pointer focus: enter where this viewer's
        // pointer is before the button/scroll goes there.
        if (v->ptr_inside && v->ptr_surface == p.surface_id) {
            wl_fixed_t x = v->ptr_x, y = v->ptr_y;
            to_surface(v, v->ptr_surface, &x, &y);
            seat_send_pointer_enter(state, v->ptr_surface, x, y);
        }
    }

    // Only forward events from the current primary viewer.
    if (!v->is_primary) return;

    wl_fixed_t px = (wl_fixed_t)p.x, py = (wl_fixed_t)p.y;
    to_surface(v, p.surface_id, &px, &py);

    switch (type) {
    case XWM_PTR_ENTER:
        seat_send_pointer_enter(state, p.surface_id, px, py);
        break;
    case XWM_PTR_LEAVE:
        seat_send_pointer_leave(state, p.surface_id);
        break;
    case XWM_PTR_MOTION:
        seat_send_pointer_motion(state, p.surface_id, p.time_ms, px, py);
        break;
    case XWM_PTR_BUTTON:
        XWM_LOG_DEBUG << "session: PTR_BUTTON surface_id=" << p.surface_id
                      << " state=" << p.button_state << std::endl;
        if (p.button_state == WL_POINTER_BUTTON_STATE_PRESSED)
            xdg_shell_dismiss_popups(state, p.surface_id);
        seat_send_pointer_button(state, p.surface_id, p.time_ms, p.button, p.button_state);
        break;
    case XWM_PTR_AXIS:
        seat_send_pointer_axis(state, p.surface_id, p.time_ms, p.button, (wl_fixed_t)p.x);
        break;
    case XWM_PTR_SCROLL: {
        xwm_ptr_scroll s;
        memcpy(&s, data + sizeof(xwm_input_ptr), sizeof(s));
        seat_send_pointer_scroll(state, p.surface_id, p.time_ms, s);
        break;
    }
    default:
        break;
    }
}

// A viewer's real compositor set a new selection: remembered, and offered to
// apps if it is the primary viewer.
static void on_sel_incoming(viewer_conn *v, const uint8_t *data, size_t size, xwm_sel_kind kind)
{
    if (size < sizeof(xwm_sel_offer_hdr) || size > MAX_SEL_OFFER_BYTES) return;
    xwm_sel_offer_hdr oh;
    memcpy(&oh, data, sizeof(oh));
    if (oh.num_mimes > MAX_SEL_MIMES) {
        fprintf(stderr, "session: SEL_INCOMING with %u MIME types rejected\n", oh.num_mimes);
        return;
    }
    std::vector<std::string> mimes;
    const char              *p   = (const char *)(data + sizeof(xwm_sel_offer_hdr));
    size_t                   rem = size - sizeof(xwm_sel_offer_hdr);
    bool                     ok  = true;
    for (uint32_t i = 0; i < oh.num_mimes; ++i) {
        size_t len = strnlen(p, rem);
        // Each entry must be NUL-terminated within the payload.
        if (len == rem) {
            ok = false;
            break;
        }
        // Skip entries that can't round-trip through xwm_sel_req.mime.
        if (len > 0 && len < sizeof(xwm_sel_req::mime)) mimes.emplace_back(p, len);
        p += len + 1;
        rem -= len + 1;
    }
    if (!ok) {
        fprintf(stderr, "session: malformed SEL_INCOMING rejected\n");
        return;
    }
    v->sel_mimes[kind] = mimes;
    if (v->is_primary && v->sess->sel_viewer_id == v->id) set_incoming(v->sess->state, kind, mimes);
}

// Data from the real compositor's selection.  Only matched against
// requests sent to this viewer (see data_device).
static void on_sel_fetched(viewer_conn *v, const uint8_t *data, size_t size, xwm_sel_kind kind)
{
    xwm_sel_data_hdr dh;
    if (!read_payload(data, size, &dh)) return;
    dh.mime[sizeof(dh.mime) - 1] = '\0';
    const uint8_t *data_ptr      = data + sizeof(xwm_sel_data_hdr);
    size_t         avail         = size - sizeof(xwm_sel_data_hdr);
    uint32_t       nbytes        = (uint32_t)std::min((size_t)dh.nbytes, avail);
    data_device_deliver_incoming_fetch(v->sess->state, v->id, kind, dh.mime, data_ptr, nbytes);
}

// The app's clipboard, primary selection or drag data in a MIME type
// (primary viewer only).
static void on_source_req(viewer_conn *v, const uint8_t *data, size_t size, xwm_source_kind kind)
{
    xwm_sel_req req;
    if (!read_payload(data, size, &req)) return;
    req.mime[sizeof(req.mime) - 1] = '\0';
    xwm_state   *state             = v->sess->state;
    wl_resource *source            = kind == XWM_SOURCE_DND       ? state->dnd_source
                                     : kind == XWM_SOURCE_PRIMARY ? state->psel_source
                                                                  : state->sel_source;
    begin_source_read(v->sess, source, req.mime, v->id, kind);
}

// One complete message from a viewer.
static void handle_viewer_message(viewer_conn *v, const xwm_msg_header &hdr, const uint8_t *data,
                                  size_t size)
{
    xwm_state *state   = v->sess->state;
    const bool primary = v->is_primary;
    const auto type    = (xwm_msg_type)hdr.msg_type;
    // Before ATTACH_ACK a connection may only attach or ask to run a program.
    if (!v->attached && type != XWM_MSG_ATTACH_ACK && type != XWM_MSG_RUN) return;
    switch (type) {
    case XWM_MSG_ATTACH_ACK:
        on_attach_ack(v, data, size);
        break;
    case XWM_MSG_RUN:
        handle_run(v, data, size);
        break;
    case XWM_MSG_VIEWER_OUTPUT:
        on_viewer_output(v, data, size);
        break;
    case XWM_MSG_VIEWER_KEYMAP:
        on_viewer_keymap(v, data, size);
        break;
    case XWM_MSG_VIEWER_FEATURES: {
        xwm_viewer_features f;
        if (!read_payload(data, size, &f)) break;
        v->features = f.flags;
        if (v->is_primary) apply_primary_env(v->sess);
        break;
    }
    case XWM_MSG_INPUT_KEY:
        on_input_key(v, data, size);
        break;
    case XWM_MSG_INPUT_PTR:
        on_input_ptr(v, data, size);
        break;
    case XWM_MSG_SEL_FETCHED:
        on_sel_fetched(v, data, size, XWM_SEL_CLIPBOARD);
        break;
    case XWM_MSG_PSEL_FETCHED:
        on_sel_fetched(v, data, size, XWM_SEL_PRIMARY);
        break;
    // Every viewer's selections are remembered (the primary's are offered).
    case XWM_MSG_SEL_INCOMING:
        on_sel_incoming(v, data, size, XWM_SEL_CLIPBOARD);
        break;
    case XWM_MSG_PSEL_INCOMING:
        on_sel_incoming(v, data, size, XWM_SEL_PRIMARY);
        break;
    // Only the primary viewer places popups (it was asked), configures
    // windows, and reads or sets the app's selection and drags.
    case XWM_MSG_POPUP_PLACED: {
        xwm_popup_placed m;
        if (primary && read_payload(data, size, &m)) xdg_shell_popup_placed(state, &m);
        break;
    }
    case XWM_MSG_POPUP_DONE: {
        xwm_popup_done m;
        if (primary && read_payload(data, size, &m)) xdg_shell_popup_done(state, m.surface_id);
        break;
    }
    case XWM_MSG_SURFACE_CONFIGURE: {
        xwm_surface_configure c;
        if (primary && read_payload(data, size, &c)) handle_surface_configure(state, v, &c);
        break;
    }
    case XWM_MSG_SEL_REQ:
        if (primary) on_source_req(v, data, size, XWM_SOURCE_SELECTION);
        break;
    case XWM_MSG_PSEL_REQ:
        if (primary) on_source_req(v, data, size, XWM_SOURCE_PRIMARY);
        break;
    case XWM_MSG_DND_DATA_REQ:
        if (primary) on_source_req(v, data, size, XWM_SOURCE_DND);
        break;
    default: // unknown (newer) messages are skipped
        break;
    }
}

// Read everything currently available, then dispatch every complete message.
// Returns false if the viewer was disconnected.
static bool viewer_read(viewer_conn *v)
{
    bool eof = false;
    for (;;) {
        // Read straight into inbuf, growing it in 64 KiB steps.
        size_t old = v->inbuf.size();
        v->inbuf.resize(old + 65536);
        ssize_t n = recv(v->fd, v->inbuf.data() + old, 65536, MSG_DONTWAIT);
        if (n < 0) {
            v->inbuf.resize(old);
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            eof = true;
            break;
        }
        v->inbuf.resize(old + (size_t)n);
        if (n == 0) {
            eof = true;
            break;
        }

        // Don't buffer unboundedly ahead of parsing: one max message plus header.
        if (v->inbuf.size() > MAX_INBOUND_PAYLOAD + 2 * sizeof(xwm_msg_header)) break;
    }

    // Parse complete messages.
    size_t off = 0;
    while (!v->dead && v->inbuf.size() - off >= sizeof(xwm_msg_header)) {
        xwm_msg_header hdr;
        memcpy(&hdr, v->inbuf.data() + off, sizeof(hdr));
        // Reject oversized payloads before buffering them — prevents OOM
        // from malformed messages.
        if (hdr.payload_length > MAX_INBOUND_PAYLOAD) {
            fprintf(stderr, "session: payload %u exceeds limit, disconnecting\n",
                    hdr.payload_length);
            viewer_disconnect(v);
            return false;
        }
        size_t total = sizeof(hdr) + hdr.payload_length;
        if (v->inbuf.size() - off < total) break; // wait for the rest
        handle_viewer_message(v, hdr, v->inbuf.data() + off + sizeof(hdr), hdr.payload_length);
        off += total;
    }
    if (v->dead) return false;
    if (off > 0) v->inbuf.erase(v->inbuf.begin(), v->inbuf.begin() + (ptrdiff_t)off);
    // Release memory held after a large message has been consumed.
    if (v->inbuf.capacity() > (size_t)1024 * 1024 && v->inbuf.size() < 65536)
        std::vector<uint8_t>(v->inbuf).swap(v->inbuf);

    if (eof) {
        viewer_disconnect(v);
        return false;
    }

    // Bound memory held by incomplete messages across all viewers.
    if (!v->inbuf.empty()) {
        size_t total = 0;
        for (auto *o : v->sess->viewers)
            if (!o->dead) total += o->inbuf.size();
        if (total > MAX_INBOUND_TOTAL) {
            fprintf(stderr,
                    "session: pending viewer input %zu bytes exceeds limit, "
                    "disconnecting fd=%d\n",
                    total, v->fd);
            viewer_disconnect(v);
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// fd callback for a viewer socket: readable and/or writable
// ---------------------------------------------------------------------------
static int on_viewer_event(int /*fd*/, uint32_t mask, void *data)
{
    auto *v = (viewer_conn *)data;
    if (v->dead) return 0;

    if (mask & WL_EVENT_WRITABLE) viewer_flush(v);
    if (v->dead) return 0;

    // Drain readable data even on HANGUP so a final message isn't lost.
    if (mask & (WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        if (!viewer_read(v)) return 0;
    }

    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) viewer_disconnect(v);
    return 0;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void session_surface_move_requested(struct xwm_state *state, uint32_t surface_id)
{
    if (!state || !state->session) return;
    xwm_surface_move msg{};
    msg.surface_id = surface_id;
    send_to_primary(state->session, XWM_MSG_SURFACE_MOVE, &msg, sizeof(msg));
}

void session_surface_resize_requested(struct xwm_state *state, uint32_t surface_id, uint32_t edges)
{
    if (!state || !state->session) return;
    xwm_surface_resize msg{};
    msg.surface_id = surface_id;
    msg.edges      = edges;
    send_to_primary(state->session, XWM_MSG_SURFACE_RESIZE, &msg, sizeof(msg));
}

void session_surface_maximize_requested(struct xwm_state *state, uint32_t surface_id)
{
    if (!state || !state->session) return;
    xwm_surface_maximize msg{};
    msg.surface_id = surface_id;
    send_to_primary(state->session, XWM_MSG_SURFACE_MAXIMIZE, &msg, sizeof(msg));
}

void session_surface_unmaximize_requested(struct xwm_state *state, uint32_t surface_id)
{
    if (!state || !state->session) return;
    xwm_surface_unmaximize msg{};
    msg.surface_id = surface_id;
    send_to_primary(state->session, XWM_MSG_SURFACE_UNMAXIMIZE, &msg, sizeof(msg));
}

void session_surface_fullscreen_requested(struct xwm_state *state, uint32_t surface_id, bool on)
{
    if (!state || !state->session) return;
    xwm_surface_fullscreen msg{surface_id, on ? 1u : 0u};
    send_to_primary(state->session, XWM_MSG_SURFACE_FULLSCREEN, &msg, sizeof(msg));
}

void session_surface_minimize_requested(struct xwm_state *state, uint32_t surface_id)
{
    if (!state || !state->session) return;
    xwm_surface_minimize msg{surface_id};
    send_to_primary(state->session, XWM_MSG_SURFACE_MINIMIZE, &msg, sizeof(msg));
}

bool session_init(struct xwm_state *state, const char *name)
{
    auto *sess     = new xwm_session{};
    sess->state    = state;
    sess->name     = name;
    state->session = sess;

    // Frame compression: XWM_FRAME_COMPRESS=0 disables it; updates larger
    // than XWM_FRAME_COMPRESS_MAX bytes (raw) are compressed on a worker
    // thread, or sent uncompressed with XWM_FRAME_WORKER=0.  Viewers at
    // protocol 12+ get zstd, unless XWM_FRAME_ZSTD=0 (then zlib, as older
    // viewers do).
    if (const char *c = getenv("XWM_FRAME_COMPRESS"))
        sess->frame_opts.compress = strcmp(c, "0") != 0;
    if (const char *z = getenv("XWM_FRAME_ZSTD")) sess->zstd = strcmp(z, "0") != 0;
    if (const char *m = getenv("XWM_FRAME_COMPRESS_MAX")) {
        char *end            = nullptr;
        errno                = 0;
        unsigned long long n = strtoull(m, &end, 10);
        if (m[0] >= '0' && m[0] <= '9' && end != m && *end == '\0' && errno == 0 && n <= SIZE_MAX)
            sess->frame_opts.compress_max_bytes = (size_t)n;
        else
            fprintf(stderr, "session: ignoring invalid XWM_FRAME_COMPRESS_MAX=%s\n", m);
    }

    {
        const char *wk = getenv("XWM_FRAME_WORKER");
        if (!wk || strcmp(wk, "0") != 0) frame_worker_start(sess);
    }

    if (const char *lim = getenv("XWM_VIEWER_QUEUE_LIMIT")) {
        char *end            = nullptr;
        errno                = 0;
        unsigned long long v = strtoull(lim, &end, 10);
        // strtoull accepts a leading '-' (wrapping the value); require digits only.
        if (lim[0] >= '0' && lim[0] <= '9' && end != lim && *end == '\0' && errno == 0 && v > 0 &&
            v <= SIZE_MAX)
            sess->outbound_limit = (size_t)v;
        else
            fprintf(stderr, "session: ignoring invalid XWM_VIEWER_QUEUE_LIMIT=%s\n", lim);
    }

    const char *runtime = getenv("XDG_RUNTIME_DIR");
    // libwayland already refused to start without it; never fall back to a
    // shared directory such as /tmp.
    if (!runtime || !*runtime) {
        fprintf(stderr, "session: XDG_RUNTIME_DIR is not set\n");
        return false;
    }
    snprintf(sess->sock_path, sizeof(sess->sock_path), "%s/xwm-%s.viewer.sock", runtime, name);

    // Remove stale socket
    unlink(sess->sock_path);

    sess->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (sess->listen_fd < 0) {
        perror("session: socket");
        return false;
    }

    struct sockaddr_un addr {
    };
    addr.sun_family = AF_UNIX;
    // sock_path is at most 107 chars (XDG_RUNTIME_DIR is typically short)
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sess->sock_path);

    // Owner only from the start: bind creates the file with the umask, and
    // a chmod afterwards would leave a window for other users to connect.
    mode_t old_mask = umask(0077);
    int    bound    = bind(sess->listen_fd, (struct sockaddr *)&addr, sizeof(addr));
    umask(old_mask);
    if (bound < 0) {
        perror("session: bind");
        close(sess->listen_fd);
        sess->listen_fd = -1;
        return false;
    }
    if (listen(sess->listen_fd, 8) < 0) {
        perror("session: listen");
        close(sess->listen_fd);
        sess->listen_fd = -1;
        return false;
    }

    sess->accept_source =
        wl_event_loop_add_fd(wl_display_get_event_loop(state->display), sess->listen_fd,
                             WL_EVENT_READABLE, on_viewer_accept, sess);

    std::cout << "session: viewer socket " << sess->sock_path << std::endl;
    return true;
}

void session_destroy(struct xwm_state *state)
{
    auto *sess = state->session;
    if (!sess) return;

    frame_worker_stop(sess);

    // Close viewer connections (removes their event sources first)
    for (auto *v : sess->viewers) viewer_disconnect(v);
    reap_dead_viewers(sess);

    if (sess->accept_source) {
        wl_event_source_remove(sess->accept_source);
        sess->accept_source = nullptr;
    }

    session_clipboard_destroy(sess);

    // Close listening socket and remove the Unix socket file
    if (sess->listen_fd >= 0) {
        close(sess->listen_fd);
        sess->listen_fd = -1;
    }
    if (sess->sock_path[0]) unlink(sess->sock_path);

    delete sess;
    state->session = nullptr;
}

void session_surface_removed(struct xwm_state *state, uint32_t surface_id)
{
    auto *sess = state->session;
    if (!sess) return;

    for (auto *v : sess->viewers)
        if (!v->dead) viewer_forget_surface(v, surface_id);
    sess->frame_cache_by_surface.erase(surface_id);

    xwm_surface_del sd{surface_id};
    viewers_broadcast(sess, build_msg(XWM_MSG_SURFACE_DEL, &sd, sizeof(sd)));
}

void session_surface_set_title(struct xwm_state *state, uint32_t surface_id, const char *title)
{
    auto *sess = state->session;
    if (!sess) return;

    xwm_surface_title st{surface_id};
    strncpy(st.title, title, sizeof(st.title) - 1);
    viewers_broadcast(sess, build_msg(XWM_MSG_SURFACE_TITLE, &st, sizeof(st)));
}

void session_surface_set_app_id(struct xwm_state *state, uint32_t surface_id, const char *app_id)
{
    auto *sess = state->session;
    if (!sess) return;

    xwm_surface_app_id sa{surface_id};
    strncpy(sa.app_id, app_id, sizeof(sa.app_id) - 1);
    viewers_broadcast(sess, build_msg(XWM_MSG_SURFACE_APP_ID, &sa, sizeof(sa)));
}

void session_surface_responsive(struct xwm_state *state, uint32_t surface_id, bool responsive)
{
    auto *sess = state->session;
    if (!sess) return;
    xwm_surface_responsive m{surface_id, responsive ? 1u : 0u};
    viewers_broadcast(sess, build_msg(XWM_MSG_SURFACE_RESPONSIVE, &m, sizeof(m)));
}

const char *session_socket_path(struct xwm_state *state)
{
    if (!state->session) return nullptr;
    return state->session->sock_path;
}

void session_send_cursor(struct xwm_state *state, struct xwm_surface_data *surf, int32_t hotspot_x,
                         int32_t hotspot_y)
{
    auto *sess = state->session;
    if (!sess) return;

    xwm_cursor hdr{};
    hdr.hotspot_x = hotspot_x;
    hdr.hotspot_y = hotspot_y;
    hdr.width     = surf ? (uint32_t)surf->snapshot_width : 0;
    hdr.height    = surf ? (uint32_t)surf->snapshot_height : 0;
    hdr.scale     = surf ? (uint32_t)std::max(surf->snapshot_scale, 1) : 1;

    const bool has_px = surf && !surf->snapshot.empty();
    viewers_broadcast(sess,
                      build_msg2(XWM_MSG_CURSOR, &hdr, sizeof(hdr),
                                 has_px ? surf->snapshot.data() : nullptr,
                                 has_px ? surf->snapshot.size() : 0),
                      CURSOR_KEY);
}

void session_send_cursor_shape(struct xwm_state *state, uint32_t shape)
{
    auto *sess = state->session;
    if (!sess) return;
    xwm_cursor_shape cs{shape};
    auto             buf = build_msg(XWM_MSG_CURSOR_SHAPE, &cs, sizeof(cs));
    // Index loop: viewer_enqueue may disconnect (but never erases) viewers.
    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        viewer_conn *v = sess->viewers[i];
        if (viewer_live(v) && v->version >= 13) viewer_enqueue(v, buf, CURSOR_KEY);
    }
}

msg_buf surface_stack_msg(const xwm_surface_data *surf)
{
    if (!surf->restacked) return {};
    auto              ids = surface_stack_ids(surf);
    xwm_surface_stack hdr{surf->id, (uint32_t)ids.size()};
    return build_msg2(XWM_MSG_SURFACE_STACK, &hdr, sizeof(hdr), ids.data(),
                      ids.size() * sizeof(uint32_t));
}

static void send_stack(xwm_session *sess, const xwm_surface_data *surf, viewer_conn *only)
{
    auto buf = surface_stack_msg(surf);
    if (!buf) return;
    // Index loop: viewer_enqueue may disconnect (but never erases) viewers.
    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        viewer_conn *v = sess->viewers[i];
        if ((!only || v == only) && viewer_live(v) && v->version >= 15) viewer_enqueue(v, buf);
    }
}

void session_surface_viewport(struct xwm_state *state, const xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess) return;
    auto buf = build_msg(XWM_MSG_SURFACE_VIEWPORT, &surf->snapshot_viewport,
                         sizeof(surf->snapshot_viewport));
    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        viewer_conn *v = sess->viewers[i];
        if (viewer_live(v) && v->version >= 16) viewer_enqueue(v, buf);
    }
}

void session_surface_stack(struct xwm_state *state, const xwm_surface_data *surf)
{
    if (state->session) send_stack(state->session, surf, nullptr);
}

void session_popup_moved(struct xwm_state *state, const xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess) return;
    int32_t x, y;
    surface_popup_viewer_pos(state, surf, &x, &y);
    xwm_popup_position msg{surf->id, x, y};
    viewers_broadcast(sess, build_msg(XWM_MSG_POPUP_POSITION, &msg, sizeof(msg)));
}

// Toplevels' window geometry goes to viewers from protocol 19, popups' from 23.
static uint32_t session_geometry_version(const xwm_surface_data *surf)
{
    return surf->role == XWM_SURFACE_ROLE_TOPLEVEL ? 19 : 23;
}

void session_surface_geometry(struct xwm_state *state, const xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess) return;
    auto buf = build_msg(XWM_MSG_SURFACE_GEOMETRY, &surf->viewer_geom, sizeof(surf->viewer_geom));
    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        viewer_conn *v = sess->viewers[i];
        if (viewer_live(v) && v->version >= session_geometry_version(surf)) viewer_enqueue(v, buf);
    }
}

void session_surface_decoration(struct xwm_state *state, const xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess) return;
    xwm_surface_decoration m{surf->id, surf->decoration_mode};
    auto                   buf = build_msg(XWM_MSG_SURFACE_DECORATION, &m, sizeof(m));
    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        viewer_conn *v = sess->viewers[i];
        if (viewer_live(v) && v->version >= 22) viewer_enqueue(v, buf);
    }
}

void session_surface_parent(struct xwm_state *state, const xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess) return;
    xwm_surface_parent m{surf->id, surf->toplevel_parent};
    auto               buf = build_msg(XWM_MSG_SURFACE_PARENT, &m, sizeof(m));
    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        viewer_conn *v = sess->viewers[i];
        if (viewer_live(v) && v->version >= 24) viewer_enqueue(v, buf);
    }
}

void session_surface_window_menu(struct xwm_state *state, uint32_t surface_id, int32_t x, int32_t y)
{
    if (!state->session) return;
    xwm_surface_window_menu m{surface_id, x, y};
    send_to_primary(state->session, XWM_MSG_SURFACE_WINDOW_MENU, &m, sizeof(m));
}

void session_surface_size_limits(struct xwm_state *state, const xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess) return;
    auto buf =
        build_msg(XWM_MSG_SURFACE_SIZE_LIMITS, &surf->viewer_limits, sizeof(surf->viewer_limits));
    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        viewer_conn *v = sess->viewers[i];
        if (viewer_live(v) && v->version >= 20) viewer_enqueue(v, buf);
    }
}

void session_surface_input_region(struct xwm_state *state, const xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess) return;
    auto p = input_region_payload(surf);
    viewers_broadcast(sess, build_msg(XWM_MSG_SURFACE_INPUT_REGION, p.data(), (uint32_t)p.size()));
}

bool session_popup_place(struct xwm_state *state, const xwm_popup_place &msg,
                         const xwm_popup_place_parent &parent)
{
    auto *sess = state->session;
    if (!sess) return false;
    viewer_conn *v = primary_viewer(sess);
    if (!v) return false;
    if (v->version >= 25) {
        viewer_enqueue(v,
                       build_msg2(XWM_MSG_POPUP_PLACE, &msg, sizeof(msg), &parent, sizeof(parent)));
    } else {
        xwm_popup_place m = msg;
        m.flags &= ~XWM_POPUP_PLACE_PARENT_CONFIGURE;
        viewer_send(v, XWM_MSG_POPUP_PLACE, &m, sizeof(m));
    }
    return true;
}

void session_popup_abandon(struct xwm_state *state, uint32_t surface_id)
{
    auto *sess = state->session;
    if (!sess) return;
    xwm_popup_abandon m{surface_id};
    viewers_broadcast(sess, build_msg(XWM_MSG_POPUP_ABANDON, &m, sizeof(m)));
}
