#include "session.hpp"
#include "state.hpp"
#include "compositor.hpp"
#include "seat.hpp"
#include "../common/wire.hpp"
#include <wayland-server.h>

#include <sys/socket.h>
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
    int  fd;
    bool dead;
};

// ---------------------------------------------------------------------------
// Session state (embedded into xwm_state via xwm_session pointer)
// ---------------------------------------------------------------------------
struct xwm_session {
    int                       listen_fd;
    char                      sock_path[108]; // matches sockaddr_un.sun_path
    struct wl_event_source   *accept_source;
    struct wl_event_source   *ping_timer;
    struct wl_event_source   *viewer_sources[16]; // parallel to viewers[]
    std::vector<viewer_conn>  viewers;
    std::string               name;
    xwm_state                *state;
    // xdg_wm_base ping state
    struct wl_resource       *wm_base_res; // set when client binds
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
    std::cout << "session: viewer disconnected fd=" << v.fd << std::endl;
    if (idx < 16 && sess->viewer_sources[idx]) {
        wl_event_source_remove(sess->viewer_sources[idx]);
        sess->viewer_sources[idx] = nullptr;
    }
    close(v.fd);
    v.dead = true;
}

static void send_hello(int fd, const char *session_name)
{
    xwm_hello hello{};
    hello.version = 1;
    strncpy(hello.session_name, session_name, sizeof(hello.session_name) - 1);
    xwm_send(fd, XWM_MSG_HELLO, &hello, sizeof(hello));
}

static void send_surface_snapshot(int fd, xwm_surface_data *surf)
{
    if (surf->snapshot.empty()) return;

    // XWM_MSG_SURFACE_NEW
    xwm_surface_new sn{};
    sn.surface_id = (uint32_t)(uintptr_t)surf->self; // use resource pointer as id
    sn.width      = (uint32_t)surf->snapshot_width;
    sn.height     = (uint32_t)surf->snapshot_height;
    sn.format     = surf->snapshot_format;
    xwm_send(fd, XWM_MSG_SURFACE_NEW, &sn, sizeof(sn));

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
    memcpy(payload.data() + sizeof(fr), surf->snapshot.data(), pixel_bytes);
    xwm_send(fd, XWM_MSG_FRAME, payload.data(), (uint32_t)payload.size());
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
static int on_viewer_accept(int /*fd*/, uint32_t /*mask*/, void *data)
{
    xwm_session *sess = (xwm_session *)data;

    int client_fd = accept4(sess->listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (client_fd < 0) return 0;

    std::cout << "session: viewer connected fd=" << client_fd << std::endl;

    // Remove dead viewers before adding
    sess->viewers.erase(
        std::remove_if(sess->viewers.begin(), sess->viewers.end(),
                       [](const viewer_conn &v){ return v.dead; }),
        sess->viewers.end());

    size_t idx = sess->viewers.size();
    sess->viewers.push_back({ client_fd, false });

    // Register readable event for this viewer (to handle input messages)
    if (idx < 16) {
        sess->viewer_sources[idx] = wl_event_loop_add_fd(
            wl_display_get_event_loop(sess->state->display),
            client_fd, WL_EVENT_READABLE,
            on_viewer_readable, sess);
    }

    send_hello(client_fd, sess->name.c_str());

    // Send current state of all surfaces
    xwm_surface_data *surf;
    wl_list_for_each(surf, &sess->state->surfaces, link) {
        if (!surf->snapshot.empty())
            send_surface_snapshot(client_fd, surf);
    }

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

    switch ((xwm_msg_type)hdr.msg_type) {
    case XWM_MSG_ATTACH_ACK:
        std::cout << "session: viewer ack fd=" << fd << std::endl;
        break;

    case XWM_MSG_INPUT_KEY: {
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
        switch ((xwm_ptr_event)p->event_type) {
        case XWM_PTR_MOTION:
            seat_send_pointer_motion(sess->state, p->time_ms,
                                     (wl_fixed_t)p->x, (wl_fixed_t)p->y);
            break;
        case XWM_PTR_BUTTON:
            seat_send_pointer_button(sess->state, p->time_ms,
                                     p->button, p->button_state);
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
bool session_init(struct xwm_state *state, const char *name)
{
    auto *sess = new xwm_session{};
    sess->state = state;
    sess->name  = name;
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

void session_broadcast_frame(struct xwm_state *state, struct xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess || surf->snapshot.empty()) return;

    uint32_t surface_id = (uint32_t)(uintptr_t)surf->self;
    uint32_t pixel_bytes = (uint32_t)surf->snapshot.size();

    xwm_frame fr{};
    fr.surface_id       = surface_id;
    fr.width            = (uint32_t)surf->snapshot_width;
    fr.height           = (uint32_t)surf->snapshot_height;
    fr.format           = surf->snapshot_format;
    fr.encoding         = XWM_ENC_RAW;
    fr.num_rects        = 0;
    fr.pixel_data_bytes = pixel_bytes;

    std::vector<uint8_t> payload(sizeof(fr) + pixel_bytes);
    memcpy(payload.data(), &fr, sizeof(fr));
    memcpy(payload.data() + sizeof(fr), surf->snapshot.data(), pixel_bytes);

    for (size_t i = 0; i < sess->viewers.size(); ++i) {
        auto &v = sess->viewers[i];
        if (v.dead) continue;
        if (!xwm_send(v.fd, XWM_MSG_FRAME, payload.data(), (uint32_t)payload.size())) {
            viewer_disconnect(sess, i);
        }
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

const char *session_socket_path(struct xwm_state *state)
{
    if (!state->session) return nullptr;
    return state->session->sock_path;
}
