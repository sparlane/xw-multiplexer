#include "session.hpp"
#include "state.hpp"
#include "compositor.hpp"
#include "seat.hpp"
#include "xdg_shell.hpp"
#include "../common/wire.hpp"
#include "../xdg-shell-server.h"
#include <wayland-server.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <zlib.h>

#include <vector>
#include <string>
#include <algorithm>
#include <iostream>

// ---------------------------------------------------------------------------
// Per-viewer connection
// ---------------------------------------------------------------------------
struct viewer_conn {
    int      fd;
    bool     dead;
    bool     use_zlib;   // true for TCP viewers (negotiated in HELLO)
    bool     is_primary; // owns input (first connected, or explicit claim)
};

// ---------------------------------------------------------------------------
// Session state (embedded into xwm_state via xwm_session pointer)
// ---------------------------------------------------------------------------
struct xwm_session {
    int                       listen_fd;     // Unix domain socket
    int                       tcp_fd;        // TCP socket (-1 if unused)
    char                      sock_path[108];
    struct wl_event_source   *accept_source;
    struct wl_event_source   *tcp_source;
    struct wl_event_source   *ping_timer;
    struct wl_event_source   *viewer_sources[32]; // parallel to viewers[]
    std::vector<viewer_conn>  viewers;
    std::string               name;
    xwm_state                *state;
    uint32_t                  ping_serial;
    bool                      ping_pending;
};

// Forward declarations
static int on_viewer_accept(int fd, uint32_t mask, void *data);
static int on_viewer_readable(int fd, uint32_t mask, void *data);
static int on_ping_timer(void *data);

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
    if (idx < 32 && sess->viewer_sources[idx]) {
        wl_event_source_remove(sess->viewer_sources[idx]);
        sess->viewer_sources[idx] = nullptr;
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
    xwm_send(fd, XWM_MSG_HELLO, &hello, sizeof(hello));
}

static void send_surface_move(int fd, uint32_t surface_id)
{
    xwm_surface_move msg{};
    msg.surface_id = surface_id;
    xwm_send(fd, XWM_MSG_SURFACE_MOVE, &msg, sizeof(msg));
}

static void send_surface_resize(int fd, uint32_t surface_id, uint32_t edges)
{
    xwm_surface_resize msg{};
    msg.surface_id = surface_id;
    msg.edges = edges;
    xwm_send(fd, XWM_MSG_SURFACE_RESIZE, &msg, sizeof(msg));
}

static void send_surface_maximize(int fd, uint32_t surface_id)
{
    xwm_surface_maximize msg{};
    msg.surface_id = surface_id;
    xwm_send(fd, XWM_MSG_SURFACE_MAXIMIZE, &msg, sizeof(msg));
}

static void send_surface_unmaximize(int fd, uint32_t surface_id)
{
    xwm_surface_unmaximize msg{};
    msg.surface_id = surface_id;
    xwm_send(fd, XWM_MSG_SURFACE_UNMAXIMIZE, &msg, sizeof(msg));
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
    sn.surface_id = (uint32_t)(uintptr_t)surf->self; // use resource pointer as id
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
static void accept_viewer(xwm_session *sess, int client_fd, bool use_zlib)
{
    std::cout << "session: viewer connected fd=" << client_fd
              << (use_zlib ? " (zlib)" : " (raw)") << std::endl;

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
    if (idx >= 32) { close(client_fd); return; }
    sess->viewers.push_back({ client_fd, false, use_zlib, !has_primary });

    // Register readable event
    sess->viewer_sources[idx] = wl_event_loop_add_fd(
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

    accept_viewer(sess, client_fd, /*use_zlib=*/false);
    return 0;
}

static int on_tcp_accept(int /*fd*/, uint32_t /*mask*/, void *data)
{
    xwm_session *sess = (xwm_session *)data;

    int client_fd = accept4(sess->tcp_fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (client_fd < 0) return 0;

    // Enable TCP_NODELAY for low-latency interactive use
    int one = 1;
    setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    accept_viewer(sess, client_fd, /*use_zlib=*/true);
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
            if (sess->viewers[i].fd == fd)
                viewer_disconnect(sess, i);
        }
        return 0;
    }

    xwm_msg_header hdr;
    if (!xwm_recv_header(fd, &hdr)) {
        for (size_t i = 0; i < sess->viewers.size(); ++i) {
            if (sess->viewers[i].fd == fd)
                viewer_disconnect(sess, i);
        }
        return 0;
    }

    // Read payload
    std::vector<uint8_t> payload(hdr.payload_length);
    if (hdr.payload_length > 0) {
        ssize_t n = read(fd, payload.data(), hdr.payload_length);
        if (n != (ssize_t)hdr.payload_length) {
            for (size_t i = 0; i < sess->viewers.size(); ++i) {
                if (sess->viewers[i].fd == fd)
                    viewer_disconnect(sess, i);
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
                if ((uint32_t)(uintptr_t)s->self == p->surface_id && s->wgeom_w > 0) {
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
    sess->tcp_fd = -1;
    memset(sess->viewer_sources, 0, sizeof(sess->viewer_sources));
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
    for (size_t i = 0; i < 32; ++i) {
        if (sess->viewer_sources[i]) {
            wl_event_source_remove(sess->viewer_sources[i]);
            sess->viewer_sources[i] = nullptr;
        }
    }
    if (sess->accept_source) { wl_event_source_remove(sess->accept_source); sess->accept_source = nullptr; }
    if (sess->ping_timer)    { wl_event_source_remove(sess->ping_timer);    sess->ping_timer    = nullptr; }
    if (sess->tcp_source)    { wl_event_source_remove(sess->tcp_source);    sess->tcp_source    = nullptr; }

    // Close viewer connections
    for (auto &v : sess->viewers) {
        if (!v.dead) {
            close(v.fd);
            v.dead = true;
        }
    }

    // Close listening sockets and remove the Unix socket file
    if (sess->listen_fd >= 0) { close(sess->listen_fd); sess->listen_fd = -1; }
    if (sess->tcp_fd    >= 0) { close(sess->tcp_fd);    sess->tcp_fd    = -1; }
    unlink(sess->sock_path);

    delete sess;
    state->session = nullptr;
}

// Compress buf with zlib Z_BEST_SPEED; returns compressed data
static std::vector<uint8_t> zlib_compress(const uint8_t *buf, size_t len)
{
    uLongf bound = compressBound((uLong)len);
    std::vector<uint8_t> out(bound);
    if (compress2(out.data(), &bound, buf, (uLong)len, Z_BEST_SPEED) != Z_OK)
        return {}; // fallback to raw on failure
    out.resize(bound);
    return out;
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
        sn.surface_id = (uint32_t)(uintptr_t)surf->self;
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

    uint32_t surface_id  = (uint32_t)(uintptr_t)surf->self;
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

    // Pre-compute compressed version for TCP viewers
    std::vector<uint8_t> zlib_data;

    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        auto &v = sess->viewers[i];
        if (v.dead) continue;

        xwm_frame fr{};
        fr.surface_id = surface_id;
        fr.width      = surf_w;
        fr.height     = surf_h;
        fr.format     = fmt;
        fr.num_rects  = 0; // always send full frame for now; rects metadata included

        if (v.use_zlib) {
            // Lazy-compress on first TCP viewer
            if (zlib_data.empty())
                zlib_data = zlib_compress(surf->snapshot.data(), raw_bytes);

            if (zlib_data.empty()) {
                // Compression failed — fall back to raw
                fr.encoding         = XWM_ENC_RAW;
                fr.pixel_data_bytes = raw_bytes;
                std::vector<uint8_t> payload(sizeof(fr) + raw_bytes);
                memcpy(payload.data(), &fr, sizeof(fr));
                if (raw_bytes > 0)
                    memcpy(payload.data() + sizeof(fr), surf->snapshot.data(), raw_bytes);
                if (!xwm_send(v.fd, XWM_MSG_FRAME, payload.data(), (uint32_t)payload.size()))
                    viewer_disconnect(sess, i);
            } else {
                fr.encoding         = XWM_ENC_ZLIB;
                fr.pixel_data_bytes = (uint32_t)zlib_data.size();
                std::vector<uint8_t> payload(sizeof(fr) + zlib_data.size());
                memcpy(payload.data(), &fr, sizeof(fr));
                if (!zlib_data.empty())
                    memcpy(payload.data() + sizeof(fr), zlib_data.data(), zlib_data.size());
                if (!xwm_send(v.fd, XWM_MSG_FRAME, payload.data(), (uint32_t)payload.size()))
                    viewer_disconnect(sess, i);
            }
        } else {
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
}

bool session_listen_tcp(struct xwm_state *state, const char *host, uint16_t port)
{
    auto *sess = state->session;
    if (!sess) return false;

    sess->tcp_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (sess->tcp_fd < 0) { perror("session_listen_tcp: socket"); return false; }

    int one = 1;
    setsockopt(sess->tcp_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    addr.sin_addr.s_addr = host ? inet_addr(host) : INADDR_ANY;

    if (bind(sess->tcp_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("session_listen_tcp: bind"); close(sess->tcp_fd); sess->tcp_fd = -1; return false;
    }
    if (listen(sess->tcp_fd, 8) < 0) {
        perror("session_listen_tcp: listen"); close(sess->tcp_fd); sess->tcp_fd = -1; return false;
    }

    sess->tcp_source = wl_event_loop_add_fd(
        wl_display_get_event_loop(state->display),
        sess->tcp_fd, WL_EVENT_READABLE,
        on_tcp_accept, sess);

    std::cout << "session: TCP viewer port " << port << std::endl;
    return true;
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
