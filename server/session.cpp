#include "session.hpp"
#include "state.hpp"
#include "compositor.hpp"
#include "seat.hpp"
#include "xdg_shell.hpp"
#include "data_device.hpp"
#include "../common/wire.hpp"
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

#include <vector>
#include <string>
#include <algorithm>
#include <iostream>

// ---------------------------------------------------------------------------
// Per-viewer connection
// ---------------------------------------------------------------------------
struct viewer_conn {
    int                       fd;
    bool                      dead;
    bool                      is_primary; // owns input (first connected, or explicit claim)
    struct wl_event_source   *source = nullptr;
};

// ---------------------------------------------------------------------------
// Async pipe read — used for sel/DnD data from app's wl_data_source.send event
// ---------------------------------------------------------------------------
struct pending_read {
    xwm_session          *sess;
    int                   read_fd;
    int                   viewer_fd;   // viewer to respond to (-1 = cancelled)
    bool                  is_dnd;      // XWM_MSG_DND_DATA vs XWM_MSG_SEL_DATA
    char                  mime[128];
    std::vector<uint8_t>  data;
    struct wl_event_source *source;
};

static int on_pipe_readable(int /*fd*/, uint32_t mask, void *data);

// ---------------------------------------------------------------------------
// Session state (embedded into xwm_state via xwm_session pointer)
// ---------------------------------------------------------------------------
struct xwm_session {
    int                       listen_fd;     // Unix domain socket
    char                      sock_path[108];
    struct wl_event_source   *accept_source;
    struct wl_event_source   *ping_timer;
    std::vector<viewer_conn>  viewers;
    std::string               name;
    xwm_state                *state;
    uint32_t                  ping_serial;
    bool                      ping_pending;
    std::vector<pending_read *> pending_reads; // outstanding data-pipe reads
};

// Forward declarations
static int on_viewer_accept(int fd, uint32_t mask, void *data);
static int on_viewer_readable(int fd, uint32_t mask, void *data);
static int on_ping_timer(void *data);

// ---------------------------------------------------------------------------
// Helpers: find primary viewer fd
// ---------------------------------------------------------------------------
static int primary_viewer_fd(xwm_session *sess)
{
    for (auto &v : sess->viewers)
        if (!v.dead && v.is_primary) return v.fd;
    return -1;
}

// ---------------------------------------------------------------------------
// Async pipe-read callback (for outgoing clipboard / DnD data from the app)
// ---------------------------------------------------------------------------
static int on_pipe_readable(int /*fd*/, uint32_t mask, void *data)
{
    auto *pr = (pending_read *)data;

    if (mask & WL_EVENT_READABLE) {
        uint8_t buf[4096];
        ssize_t n;
        while ((n = read(pr->read_fd, buf, sizeof(buf))) > 0)
            pr->data.insert(pr->data.end(), buf, buf + (size_t)n);
        // If only READABLE fired (no HANGUP yet) and we got EAGAIN, keep waiting
        if (!(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
            return 0;
    }

    // Pipe closed by app (or error) — send whatever we read to the viewer
    wl_event_source_remove(pr->source);
    pr->source = nullptr;
    close(pr->read_fd);
    pr->read_fd = -1;

    if (pr->viewer_fd >= 0) {
        xwm_sel_data_hdr hdr{};
        memcpy(hdr.mime, pr->mime, sizeof(hdr.mime));
        hdr.mime[sizeof(hdr.mime) - 1] = '\0';
        hdr.nbytes = (uint32_t)pr->data.size();

        auto msg_type = pr->is_dnd ? XWM_MSG_DND_DATA : XWM_MSG_SEL_DATA;
        std::vector<uint8_t> payload(sizeof(hdr) + pr->data.size());
        memcpy(payload.data(), &hdr, sizeof(hdr));
        if (!pr->data.empty())
            memcpy(payload.data() + sizeof(hdr), pr->data.data(), pr->data.size());
        xwm_send(pr->viewer_fd, msg_type,
                 payload.data(), (uint32_t)payload.size());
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
static void begin_source_read(xwm_session *sess, struct wl_resource *source_res,
                               const char *mime, int viewer_fd, bool is_dnd)
{
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) < 0) return;
    // Only the read end needs to be non-blocking; write end is for the app
    int flags = fcntl(pipefd[1], F_GETFL, 0);
    if (flags >= 0) fcntl(pipefd[1], F_SETFL, flags & ~O_NONBLOCK);

    wl_data_source_send_send(source_res, mime, pipefd[1]);
    close(pipefd[1]);

    auto *pr = new pending_read{};
    pr->sess      = sess;
    pr->read_fd   = pipefd[0];
    pr->viewer_fd = viewer_fd;
    pr->is_dnd    = is_dnd;
    strncpy(pr->mime, mime, sizeof(pr->mime) - 1);
    pr->source = wl_event_loop_add_fd(
        wl_display_get_event_loop(sess->state->display),
        pipefd[0], WL_EVENT_READABLE | WL_EVENT_HANGUP,
        on_pipe_readable, pr);
    sess->pending_reads.push_back(pr);
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static void viewer_disconnect(xwm_session *sess, size_t idx)
{
    auto &v = sess->viewers[idx];
    if (v.dead) return;
    bool was_primary = v.is_primary;
    std::cout << "session: viewer disconnected fd=" << v.fd
              << (was_primary ? " (was primary)" : "") << std::endl;
    if (v.source) {
        wl_event_source_remove(v.source);
        v.source = nullptr;
    }
    close(v.fd);
    v.dead = true;

    // If this was the primary, promote the first surviving viewer
    if (was_primary) {
        for (auto &other : sess->viewers) {
            if (!other.dead) {
                other.is_primary = true;
                std::cout << "session: promoted fd=" << other.fd << " to primary\n";
                break;
            }
        }
    }
}

static void handle_surface_configure(xwm_state *state, const xwm_surface_configure *msg)
{
    xdg_shell_handle_surface_configure(state, msg);
}

static void send_hello(int fd, const char *session_name)
{
    xwm_hello hello{};
    hello.version = 1;
    strncpy(hello.session_name, session_name, sizeof(hello.session_name) - 1);
    if (!xwm_send(fd, XWM_MSG_HELLO, &hello, sizeof(hello)))
        fprintf(stderr, "session: xwm_send HELLO failed (fd=%d)\n", fd);
}

static void send_surface_move(int fd, uint32_t surface_id)
{
    xwm_surface_move msg{};
    msg.surface_id = surface_id;
    if (!xwm_send(fd, XWM_MSG_SURFACE_MOVE, &msg, sizeof(msg)))
        fprintf(stderr, "session: xwm_send SURFACE_MOVE failed (fd=%d)\n", fd);
}

static void send_surface_resize(int fd, uint32_t surface_id, uint32_t edges)
{
    xwm_surface_resize msg{};
    msg.surface_id = surface_id;
    msg.edges = edges;
    if (!xwm_send(fd, XWM_MSG_SURFACE_RESIZE, &msg, sizeof(msg)))
        fprintf(stderr, "session: xwm_send SURFACE_RESIZE failed (fd=%d)\n", fd);
}

static void send_surface_maximize(int fd, uint32_t surface_id)
{
    xwm_surface_maximize msg{};
    msg.surface_id = surface_id;
    if (!xwm_send(fd, XWM_MSG_SURFACE_MAXIMIZE, &msg, sizeof(msg)))
        fprintf(stderr, "session: xwm_send SURFACE_MAXIMIZE failed (fd=%d)\n", fd);
}

static void send_surface_unmaximize(int fd, uint32_t surface_id)
{
    xwm_surface_unmaximize msg{};
    msg.surface_id = surface_id;
    if (!xwm_send(fd, XWM_MSG_SURFACE_UNMAXIMIZE, &msg, sizeof(msg)))
        fprintf(stderr, "session: xwm_send SURFACE_UNMAXIMIZE failed (fd=%d)\n", fd);
}

static void broadcast_surface_move(xwm_session *sess, uint32_t surface_id)
{
    for (auto &v : sess->viewers) {
        if (!v.dead && v.is_primary) {
            send_surface_move(v.fd, surface_id);
            break;
        }
    }
}

static void broadcast_surface_resize(xwm_session *sess,
                                    uint32_t surface_id,
                                    uint32_t edges)
{
    for (auto &v : sess->viewers) {
        if (!v.dead && v.is_primary) {
            send_surface_resize(v.fd, surface_id, edges);
            break;
        }
    }
}

static void broadcast_surface_maximize(xwm_session *sess, uint32_t surface_id)
{
    for (auto &v : sess->viewers) {
        if (!v.dead && v.is_primary) {
            send_surface_maximize(v.fd, surface_id);
            break;
        }
    }
}

static void broadcast_surface_unmaximize(xwm_session *sess, uint32_t surface_id)
{
    for (auto &v : sess->viewers) {
        if (!v.dead && v.is_primary) {
            send_surface_unmaximize(v.fd, surface_id);
            break;
        }
    }
}

static void send_surface_snapshot(int fd, xwm_surface_data *surf)
{
    if (surf->snapshot.empty()) return;

    // Cursor surfaces are sent as XWM_MSG_CURSOR, not as regular surfaces
    if (surf->role == XWM_SURFACE_ROLE_CURSOR) {
        xwm_cursor hdr{};
        hdr.hotspot_x = surf->state->cursor_hotspot_x;
        hdr.hotspot_y = surf->state->cursor_hotspot_y;
        hdr.width     = (uint32_t)surf->snapshot_width;
        hdr.height    = (uint32_t)surf->snapshot_height;
        uint32_t pixel_bytes = (uint32_t)surf->snapshot.size();
        std::vector<uint8_t> payload(sizeof(hdr) + pixel_bytes);
        memcpy(payload.data(), &hdr, sizeof(hdr));
        memcpy(payload.data() + sizeof(hdr), surf->snapshot.data(), pixel_bytes);
        xwm_send(fd, XWM_MSG_CURSOR, payload.data(), (uint32_t)payload.size());
        return;
    }

    // XWM_MSG_SURFACE_NEW with role info
    xwm_surface_new sn{};
    sn.surface_id = surf->id;
    sn.width      = (uint32_t)surf->snapshot_width;
    sn.height     = (uint32_t)surf->snapshot_height;
    sn.format     = surf->snapshot_format;
    sn.role         = surf->role;
    sn.parent_id  = surf->popup_parent;
    sn.popup_x    = surf->popup_x;
    sn.popup_y    = surf->popup_y;
    xwm_send(fd, XWM_MSG_SURFACE_NEW, &sn, sizeof(sn));

    // XWM_MSG_SURFACE_TITLE if not empty
    if (!surf->title.empty()) {
        xwm_surface_title st{};
        st.surface_id = sn.surface_id;
        strncpy(st.title, surf->title.c_str(), sizeof(st.title) - 1);
        xwm_send(fd, XWM_MSG_SURFACE_TITLE, &st, sizeof(st));
    }

    // XWM_MSG_SURFACE_APP_ID if not empty
    if (!surf->app_id.empty()) {
        xwm_surface_app_id sa{};
        sa.surface_id = sn.surface_id;
        strncpy(sa.app_id, surf->app_id.c_str(), sizeof(sa.app_id) - 1);
        xwm_send(fd, XWM_MSG_SURFACE_APP_ID, &sa, sizeof(sa));
    }

    // XWM_MSG_FRAME
    uint32_t pixel_bytes = (uint32_t)surf->snapshot.size();
    xwm_frame fr{};
    fr.surface_id      = sn.surface_id;
    fr.width           = sn.width;
    fr.height          = sn.height;
    fr.format          = sn.format;
    fr.encoding        = XWM_ENC_RAW;
    fr.num_rects       = 0;
    fr.pixel_data_bytes = pixel_bytes;

    // Build combined payload: frame header + pixel data
    std::vector<uint8_t> payload(sizeof(fr) + pixel_bytes);
    memcpy(payload.data(), &fr, sizeof(fr));
    if (pixel_bytes > 0)
        memcpy(payload.data() + sizeof(fr), surf->snapshot.data(), pixel_bytes);
    if (!xwm_send(fd, XWM_MSG_FRAME, payload.data(), (uint32_t)payload.size()))
        return;
}

// ---------------------------------------------------------------------------
// Ping timer — fires every 5s to send xdg_wm_base ping to connected clients
// ---------------------------------------------------------------------------
static int on_ping_timer(void *data)
{
    xwm_session *sess = (xwm_session *)data;

    // Send ping to every xdg_wm_base resource we know about
    // (In practice there's typically one client; iterate surfaces to find it)
    if (!sess->viewers.empty()) {
        // If a previous ping is still outstanding, just log a warning
        if (sess->ping_pending) {
            std::cout << "session: ping timeout warning (client slow)\n";
        }
        // We don't have direct access to wm_base resources here;
        // ping is implemented in xdg_shell.cpp via the keepalive mechanism.
        // This timer serves as a hook for future enhancement.
    }
    wl_event_source_timer_update(sess->ping_timer, 5000);
    return 0;
}

// ---------------------------------------------------------------------------
// Accept callback
// ---------------------------------------------------------------------------
static void accept_viewer(xwm_session *sess, int client_fd)
{
    std::cout << "session: viewer connected fd=" << client_fd << std::endl;

    // Remove dead viewers before adding
    sess->viewers.erase(
        std::remove_if(sess->viewers.begin(), sess->viewers.end(),
                       [](const viewer_conn &v){ return v.dead; }),
        sess->viewers.end());

    // Check if there's already a primary viewer alive
    bool has_primary = false;
    for (auto &v : sess->viewers)
        if (!v.dead && v.is_primary) { has_primary = true; break; }

    size_t idx = sess->viewers.size();
    if (idx >= 32) {
        fprintf(stderr, "session: viewer limit (32) reached, rejecting fd=%d\n", client_fd);
        close(client_fd);
        return;
    }
    sess->viewers.push_back({ client_fd, false, !has_primary });

    // Register readable event
    sess->viewers.back().source = wl_event_loop_add_fd(
        wl_display_get_event_loop(sess->state->display),
        client_fd, WL_EVENT_READABLE,
        on_viewer_readable, sess);

    send_hello(client_fd, sess->name.c_str());

    // Send current state of all surfaces (only windows)
    xwm_surface_data *surf;
    wl_list_for_each(surf, &sess->state->surfaces, link) {
        if (!surf->snapshot.empty())
            send_surface_snapshot(client_fd, surf);
    }
}

static int on_viewer_accept(int /*fd*/, uint32_t /*mask*/, void *data)
{
    xwm_session *sess = (xwm_session *)data;

    int client_fd = accept4(sess->listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (client_fd < 0) return 0;

    accept_viewer(sess, client_fd);
    return 0;
}


// ---------------------------------------------------------------------------
// Readable callback (input messages from viewer)
// ---------------------------------------------------------------------------
static int on_viewer_readable(int fd, uint32_t mask, void *data)
{
    xwm_session *sess = (xwm_session *)data;

    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        // find and disconnect this viewer
        for (size_t i = 0; i < sess->viewers.size(); ++i) {
            if (sess->viewers[i].fd == fd) { viewer_disconnect(sess, i); break; }
        }
        return 0;
    }

    xwm_msg_header hdr;
    if (!xwm_recv_header(fd, &hdr)) {
        for (size_t i = 0; i < sess->viewers.size(); ++i) {
            if (sess->viewers[i].fd == fd) { viewer_disconnect(sess, i); break; }
        }
        return 0;
    }

    // Reject oversized payloads before allocating — prevents OOM from malformed messages
    static constexpr uint32_t MAX_PAYLOAD_SIZE = 16 * 1024 * 1024; // 16 MiB
    if (hdr.payload_length > MAX_PAYLOAD_SIZE) {
        fprintf(stderr, "session: payload %u exceeds limit, disconnecting\n",
                hdr.payload_length);
        for (size_t i = 0; i < sess->viewers.size(); ++i) {
            if (sess->viewers[i].fd == fd) { viewer_disconnect(sess, i); break; }
        }
        return 0;
    }

    // Read payload
    std::vector<uint8_t> payload(hdr.payload_length);
    if (hdr.payload_length > 0) {
        ssize_t n = read(fd, payload.data(), hdr.payload_length);
        if (n != (ssize_t)hdr.payload_length) {
            for (size_t i = 0; i < sess->viewers.size(); ++i) {
                if (sess->viewers[i].fd == fd) { viewer_disconnect(sess, i); break; }
            }
            return 0;
        }
    }

    // Whichever viewer sends input becomes the primary (last-active-wins).
    // This lets any attached viewer interact; only one viewer is primary at a time.
    auto claim_primary = [&]() {
        for (auto &v : sess->viewers) {
            if (v.fd == fd && !v.is_primary) {
                std::cout << "session: fd=" << fd << " claimed primary\n";
                for (auto &other : sess->viewers)
                    other.is_primary = false;
                v.is_primary = true;
                break;
            }
        }
    };

    bool sender_is_primary = false;
    for (auto &v : sess->viewers)
        if (v.fd == fd && v.is_primary) { sender_is_primary = true; break; }

    switch ((xwm_msg_type)hdr.msg_type) {
    case XWM_MSG_ATTACH_ACK:
        std::cout << "session: viewer ack fd=" << fd << std::endl;
        break;

    case XWM_MSG_SURFACE_CONFIGURE: {
        if (!sender_is_primary) break;
        if (payload.size() < sizeof(xwm_surface_configure)) break;
        auto *c = (const xwm_surface_configure *)payload.data();
        handle_surface_configure(sess->state, c);
        break;
    }

    case XWM_MSG_INPUT_KEY: {
        claim_primary();
        if (payload.size() < sizeof(xwm_input_key)) break;
        auto *k = (const xwm_input_key *)payload.data();
        seat_send_key(sess->state, k->time_ms, k->key, k->state);
        seat_send_modifiers(sess->state,
                            k->mods_depressed, k->mods_latched,
                            k->mods_locked, k->group);
        break;
    }

    case XWM_MSG_INPUT_PTR: {
        if (payload.size() < sizeof(xwm_input_ptr)) break;
        auto *p = (const xwm_input_ptr *)payload.data();

        // PTR_ENTER transfers primary to the viewer the pointer just entered.
        // Other event types do not claim primary: a stale PTR_LEAVE from the
        // viewer the pointer just left must not un-enter the surface by
        // reclaiming primary and forwarding a spurious leave to the app.
        if ((xwm_ptr_event)p->event_type == XWM_PTR_ENTER)
            claim_primary();

        // Only forward events from the current primary viewer.
        bool now_primary = false;
        for (auto &v : sess->viewers)
            if (v.fd == fd && v.is_primary) { now_primary = true; break; }
        if (!now_primary) break;

        // Compute window-geometry offset for this surface (pixels → wl_fixed).
        // The viewer renders the cropped snapshot, so pointer coords arriving
        // here are relative to the cropped origin; add wgeom_x/y to get the
        // position in the original client surface coordinate space.
        wl_fixed_t geom_ox = 0, geom_oy = 0;
        {
            xwm_surface_data *s;
            wl_list_for_each(s, &sess->state->surfaces, link) {
                if (s->id == p->surface_id && s->wgeom_w > 0) {
                    geom_ox = wl_fixed_from_int(s->wgeom_x);
                    geom_oy = wl_fixed_from_int(s->wgeom_y);
                    break;
                }
            }
        }

        switch ((xwm_ptr_event)p->event_type) {
        case XWM_PTR_ENTER:
            seat_send_pointer_enter(sess->state, p->surface_id,
                                    (wl_fixed_t)p->x + geom_ox,
                                    (wl_fixed_t)p->y + geom_oy);
            break;
        case XWM_PTR_LEAVE:
            seat_send_pointer_leave(sess->state, p->surface_id);
            break;
        case XWM_PTR_MOTION:
            seat_send_pointer_motion(sess->state, p->time_ms,
                                     (wl_fixed_t)p->x + geom_ox,
                                     (wl_fixed_t)p->y + geom_oy);
            break;
        case XWM_PTR_BUTTON:
            std::cout << "session: PTR_BUTTON surface_id=" << p->surface_id
                      << " state=" << p->button_state << std::endl;
            if (p->button_state == WL_POINTER_BUTTON_STATE_PRESSED)
                xdg_shell_dismiss_popups(sess->state, p->surface_id);
            seat_send_pointer_button(sess->state, p->time_ms,
                                     p->button, p->button_state);
            break;
        case XWM_PTR_AXIS:
            seat_send_pointer_axis(sess->state, p->time_ms,
                                   p->button, (wl_fixed_t)p->x);
            break;
        default:
            break;
        }
        break;
    }

    case XWM_MSG_SEL_REQ: {
        // Viewer wants data from the app's clipboard source
        if (payload.size() < sizeof(xwm_sel_req)) break;
        auto *req = (const xwm_sel_req *)payload.data();
        if (!sess->state->sel_source) break;
        begin_source_read(sess, sess->state->sel_source,
                          req->mime, fd, /*is_dnd=*/false);
        break;
    }

    case XWM_MSG_SEL_INCOMING: {
        // Viewer reports that the real compositor set a new selection
        if (payload.size() < sizeof(xwm_sel_offer_hdr)) break;
        auto *hdr = (const xwm_sel_offer_hdr *)payload.data();
        std::vector<std::string> mimes;
        const char *p = (const char *)(payload.data() + sizeof(xwm_sel_offer_hdr));
        size_t      rem = payload.size() - sizeof(xwm_sel_offer_hdr);
        for (uint32_t i = 0; i < hdr->num_mimes && rem > 0; ++i) {
            size_t len = strnlen(p, rem);
            mimes.emplace_back(p, len);
            p   += len + 1;
            rem -= std::min(rem, len + 1);
        }
        data_device_set_incoming_selection(sess->state, mimes);
        break;
    }

    case XWM_MSG_SEL_FETCHED: {
        // Viewer delivered data from the real compositor's selection
        if (payload.size() < sizeof(xwm_sel_data_hdr)) break;
        auto *hdr = (const xwm_sel_data_hdr *)payload.data();
        const uint8_t *data_ptr = payload.data() + sizeof(xwm_sel_data_hdr);
        size_t avail = payload.size() - sizeof(xwm_sel_data_hdr);
        uint32_t nbytes = std::min(hdr->nbytes, (uint32_t)avail);
        data_device_deliver_incoming_fetch(sess->state, hdr->mime, data_ptr, nbytes);
        break;
    }

    case XWM_MSG_DND_DATA_REQ: {
        // Viewer wants DnD data from the app's drag source
        if (payload.size() < sizeof(xwm_sel_req)) break;
        auto *req = (const xwm_sel_req *)payload.data();
        if (!sess->state->dnd_source) break;
        begin_source_read(sess, sess->state->dnd_source,
                          req->mime, fd, /*is_dnd=*/true);
        break;
    }

    default:
        break;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void session_surface_move_requested(struct xwm_state *state, uint32_t surface_id)
{
    if (!state || !state->session) return;
    broadcast_surface_move(state->session, surface_id);
}

void session_surface_resize_requested(struct xwm_state *state,
                                      uint32_t surface_id,
                                      uint32_t edges)
{
    if (!state || !state->session) return;
    broadcast_surface_resize(state->session, surface_id, edges);
}

void session_surface_maximize_requested(struct xwm_state *state, uint32_t surface_id)
{
    if (!state || !state->session) return;
    broadcast_surface_maximize(state->session, surface_id);
}

void session_surface_unmaximize_requested(struct xwm_state *state,
                                           uint32_t surface_id)
{
    if (!state || !state->session) return;
    broadcast_surface_unmaximize(state->session, surface_id);
}

bool session_init(struct xwm_state *state, const char *name)
{
    auto *sess = new xwm_session{};
    sess->state  = state;
    sess->name   = name;
    state->session = sess;

    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime) runtime = "/tmp";
    snprintf(sess->sock_path, sizeof(sess->sock_path),
             "%s/xwm-%s.viewer.sock", runtime, name);

    // Remove stale socket
    unlink(sess->sock_path);

    sess->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (sess->listen_fd < 0) {
        perror("session: socket");
        return false;
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    // sock_path is at most 107 chars (XDG_RUNTIME_DIR is typically short)
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sess->sock_path);

    if (bind(sess->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("session: bind");
        close(sess->listen_fd);
        return false;
    }
    // Restrict socket to owner only — prevents other local users from attaching
    if (chmod(sess->sock_path, 0700) < 0)
        perror("session: chmod viewer socket");
    if (listen(sess->listen_fd, 8) < 0) {
        perror("session: listen");
        close(sess->listen_fd);
        return false;
    }

    sess->accept_source = wl_event_loop_add_fd(
        wl_display_get_event_loop(state->display),
        sess->listen_fd, WL_EVENT_READABLE,
        on_viewer_accept, sess);

    // Keepalive timer (5s)
    sess->ping_timer = wl_event_loop_add_timer(
        wl_display_get_event_loop(state->display),
        on_ping_timer, sess);
    wl_event_source_timer_update(sess->ping_timer, 5000);

    std::cout << "session: viewer socket " << sess->sock_path << std::endl;
    return true;
}

void session_destroy(struct xwm_state *state)
{
    auto *sess = state->session;
    if (!sess) return;

    // Remove event sources before closing FDs they watch
    for (auto &v : sess->viewers) {
        if (v.source) {
            wl_event_source_remove(v.source);
            v.source = nullptr;
        }
    }
    if (sess->accept_source) { wl_event_source_remove(sess->accept_source); sess->accept_source = nullptr; }
    if (sess->ping_timer)    { wl_event_source_remove(sess->ping_timer);    sess->ping_timer    = nullptr; }

    // Close viewer connections
    for (auto &v : sess->viewers) {
        if (!v.dead) {
            close(v.fd);
            v.dead = true;
        }
    }

    // Cancel any outstanding pipe reads
    for (auto *pr : sess->pending_reads) {
        if (pr->source) {
            wl_event_source_remove(pr->source);
            pr->source = nullptr;
        }
        if (pr->read_fd >= 0) { close(pr->read_fd); pr->read_fd = -1; }
        delete pr;
    }
    sess->pending_reads.clear();

    // Close listening socket and remove the Unix socket file
    if (sess->listen_fd >= 0) { close(sess->listen_fd); sess->listen_fd = -1; }
    unlink(sess->sock_path);

    delete sess;
    state->session = nullptr;
}

void session_broadcast_frame(struct xwm_state *state, struct xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess || surf->snapshot.empty()) return;

    // Don't broadcast surfaces that have no role — this covers wl_surfaces whose
    // xdg_popup was destroyed (role reset to NONE) but whose wl_surface is kept
    // alive by the client (GTK4 pattern).  If the surface later gets a new role
    // (e.g. reused for a new popup), it will be announced at that point.
    if (surf->role == XWM_SURFACE_ROLE_NONE) return;

    // On the first commit for any surface, announce it to all viewers before
    // the frame so they can set up the right surface type (popup vs toplevel).
    if (!surf->announced) {
        surf->announced = true;
        xwm_surface_new sn{};
        sn.surface_id = surf->id;
        sn.width      = (uint32_t)surf->snapshot_width;
        sn.height     = (uint32_t)surf->snapshot_height;
        sn.format     = surf->snapshot_format;
        sn.role       = surf->role;
        sn.parent_id  = surf->popup_parent;
        sn.popup_x    = surf->popup_x;
        sn.popup_y    = surf->popup_y;
        xwm_surface_app_id sa{};
        sa.surface_id = sn.surface_id;
        if (!surf->app_id.empty())
            strncpy(sa.app_id, surf->app_id.c_str(), sizeof(sa.app_id) - 1);

        for (size_t i = 0; i < sess->viewers.size(); ++i) {
            auto &v = sess->viewers[i];
            if (v.dead) continue;
            if (!xwm_send(v.fd, XWM_MSG_SURFACE_NEW, &sn, sizeof(sn))) {
                viewer_disconnect(sess, i);
                continue;
            }
            if (!surf->app_id.empty()) {
                if (!xwm_send(v.fd, XWM_MSG_SURFACE_APP_ID, &sa, sizeof(sa)))
                    viewer_disconnect(sess, i);
            }
        }
    }

    uint32_t surface_id  = surf->id;
    uint32_t raw_bytes   = (uint32_t)surf->snapshot.size();
    uint32_t surf_w      = (uint32_t)surf->snapshot_width;
    uint32_t surf_h      = (uint32_t)surf->snapshot_height;
    uint32_t fmt         = surf->snapshot_format;

    // Build damage rects list from the current surface damage
    std::vector<xwm_rect> rects;
    for (auto &dr : surf->current.damage) {
        // Clamp to surface bounds
        int32_t x1 = std::max(dr.x, 0);
        int32_t y1 = std::max(dr.y, 0);
        int32_t x2 = std::min(dr.x + dr.w, (int32_t)surf_w);
        int32_t y2 = std::min(dr.y + dr.h, (int32_t)surf_h);
        if (x2 > x1 && y2 > y1)
            rects.push_back({ (uint16_t)x1, (uint16_t)y1,
                              (uint16_t)(x2-x1), (uint16_t)(y2-y1) });
    }

    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        auto &v = sess->viewers[i];
        if (v.dead) continue;

        xwm_frame fr{};
        fr.surface_id       = surface_id;
        fr.width            = surf_w;
        fr.height           = surf_h;
        fr.format           = fmt;
        fr.num_rects        = 0;
        fr.encoding         = XWM_ENC_RAW;
        fr.pixel_data_bytes = raw_bytes;

        std::vector<uint8_t> payload(sizeof(fr) + raw_bytes);
        memcpy(payload.data(), &fr, sizeof(fr));
        if (raw_bytes > 0)
            memcpy(payload.data() + sizeof(fr), surf->snapshot.data(), raw_bytes);
        if (!xwm_send(v.fd, XWM_MSG_FRAME, payload.data(), (uint32_t)payload.size()))
            viewer_disconnect(sess, i);
    }
}

void session_surface_removed(struct xwm_state *state, uint32_t surface_id)
{
    auto *sess = state->session;
    if (!sess) return;

    xwm_surface_del sd{ surface_id };
    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        auto &v = sess->viewers[i];
        if (v.dead) continue;
        if (!xwm_send(v.fd, XWM_MSG_SURFACE_DEL, &sd, sizeof(sd)))
            viewer_disconnect(sess, i);
    }
}

void session_surface_set_title(struct xwm_state *state, uint32_t surface_id, const char *title)
{
    auto *sess = state->session;
    if (!sess) return;

    xwm_surface_title st{ surface_id };
    strncpy(st.title, title, sizeof(st.title) - 1);

    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        auto &v = sess->viewers[i];
        if (v.dead) continue;
        if (!xwm_send(v.fd, XWM_MSG_SURFACE_TITLE, &st, sizeof(st)))
            viewer_disconnect(sess, i);
    }
}

void session_surface_set_app_id(struct xwm_state *state, uint32_t surface_id, const char *app_id)
{
    auto *sess = state->session;
    if (!sess) return;

    xwm_surface_app_id sa{ surface_id };
    strncpy(sa.app_id, app_id, sizeof(sa.app_id) - 1);

    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        auto &v = sess->viewers[i];
        if (v.dead) continue;
        if (!xwm_send(v.fd, XWM_MSG_SURFACE_APP_ID, &sa, sizeof(sa)))
            viewer_disconnect(sess, i);
    }
}

const char *session_socket_path(struct xwm_state *state)
{
    if (!state->session) return nullptr;
    return state->session->sock_path;
}

// ---------------------------------------------------------------------------
// Clipboard / DnD senders
// ---------------------------------------------------------------------------

void session_send_sel_offer(struct xwm_state *state,
                             const uint8_t *payload, uint32_t len)
{
    auto *sess = state->session;
    if (!sess) return;
    int viewer_fd = primary_viewer_fd(sess);
    if (viewer_fd < 0) return;
    xwm_send(viewer_fd, XWM_MSG_SEL_OFFER, payload, len);
}

void session_send_sel_clear(struct xwm_state *state)
{
    auto *sess = state->session;
    if (!sess) return;
    int viewer_fd = primary_viewer_fd(sess);
    if (viewer_fd < 0) return;
    xwm_send(viewer_fd, XWM_MSG_SEL_CLEAR, nullptr, 0);
}

void session_send_sel_fetch(struct xwm_state *state, const char *mime)
{
    auto *sess = state->session;
    if (!sess) return;
    int viewer_fd = primary_viewer_fd(sess);
    if (viewer_fd < 0) return;
    xwm_sel_req req{};
    strncpy(req.mime, mime, sizeof(req.mime) - 1);
    xwm_send(viewer_fd, XWM_MSG_SEL_FETCH, &req, sizeof(req));
}

void session_send_dnd_start(struct xwm_state *state,
                             const std::vector<uint8_t> &payload)
{
    auto *sess = state->session;
    if (!sess) return;
    int viewer_fd = primary_viewer_fd(sess);
    if (viewer_fd < 0) return;
    xwm_send(viewer_fd, XWM_MSG_DND_START,
             payload.data(), (uint32_t)payload.size());
}

void session_send_dnd_cancel(struct xwm_state *state)
{
    auto *sess = state->session;
    if (!sess) return;
    int viewer_fd = primary_viewer_fd(sess);
    if (viewer_fd < 0) return;
    xwm_send(viewer_fd, XWM_MSG_DND_CANCEL, nullptr, 0);
}

void session_send_cursor(struct xwm_state *state, struct xwm_surface_data *surf,
                         int32_t hotspot_x, int32_t hotspot_y)
{
    auto *sess = state->session;
    if (!sess) return;

    xwm_cursor hdr{};
    hdr.hotspot_x = hotspot_x;
    hdr.hotspot_y = hotspot_y;
    hdr.width     = surf ? (uint32_t)surf->snapshot_width : 0;
    hdr.height    = surf ? (uint32_t)surf->snapshot_height : 0;

    uint32_t pixel_bytes = (surf && !surf->snapshot.empty()) ? (uint32_t)surf->snapshot.size() : 0;
    std::vector<uint8_t> payload(sizeof(hdr) + pixel_bytes);
    memcpy(payload.data(), &hdr, sizeof(hdr));
    if (pixel_bytes > 0)
        memcpy(payload.data() + sizeof(hdr), surf->snapshot.data(), pixel_bytes);

    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        auto &v = sess->viewers[i];
        if (v.dead) continue;
        if (!xwm_send(v.fd, XWM_MSG_CURSOR, payload.data(), (uint32_t)payload.size()))
            viewer_disconnect(sess, i);
    }
}
