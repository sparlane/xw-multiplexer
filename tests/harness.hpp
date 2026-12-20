#pragma once
/*
 * Small helpers shared by the C++ integration tests that play both an app
 * (a Wayland client of xw-server) and a viewer (on its viewer socket).
 *
 * A test defines TEST_NAME before including this file; CHECK() counts
 * failures in `failures` and prints them with the test's name and line.
 */
#include "../common/wire.hpp"
#include "../xdg-shell-client.h"
#include <wayland-client.h>

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <functional>
#include <vector>

#ifndef TEST_NAME
#error "define TEST_NAME before including harness.hpp"
#endif

static int failures = 0;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, TEST_NAME ": FAIL line %d: ", __LINE__);                               \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

static inline long now_ms()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

// ---------------------------------------------------------------------------
// App: one Wayland connection with the globals the tests use
// ---------------------------------------------------------------------------
struct App {
    wl_display             *dpy          = nullptr;
    wl_compositor          *comp         = nullptr;
    wl_shm                 *shm          = nullptr;
    wl_subcompositor       *sub          = nullptr;
    xdg_wm_base            *wm           = nullptr;
    wl_seat                *seat         = nullptr;
    wl_data_device_manager *ddm          = nullptr;
    bool                    answer_pings = true; // pong xdg_wm_base.ping
    int                     pings        = 0;    // pings received
    uint32_t                last_ping    = 0;    // its serial
    uint32_t                wm_version   = 1;    // xdg_wm_base version to bind
};

static void harness_ping(void *data, xdg_wm_base *b, uint32_t serial)
{
    auto *a = (App *)data;
    a->pings++;
    a->last_ping = serial;
    if (a->answer_pings) xdg_wm_base_pong(b, serial);
}
static const xdg_wm_base_listener harness_wm_listener = {harness_ping};

static void harness_global(void *d, wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
    auto *a = (App *)d;
    if (!strcmp(iface, wl_compositor_interface.name))
        a->comp = (wl_compositor *)wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        a->shm = (wl_shm *)wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_subcompositor_interface.name))
        a->sub = (wl_subcompositor *)wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
    else if (!strcmp(iface, wl_seat_interface.name))
        a->seat = (wl_seat *)wl_registry_bind(r, name, &wl_seat_interface, std::min(ver, 8u));
    else if (!strcmp(iface, wl_data_device_manager_interface.name))
        a->ddm = (wl_data_device_manager *)wl_registry_bind(r, name,
                                                            &wl_data_device_manager_interface, 3);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        a->wm = (xdg_wm_base *)wl_registry_bind(r, name, &xdg_wm_base_interface,
                                                std::min(ver, a->wm_version));
        xdg_wm_base_add_listener(a->wm, &harness_wm_listener, a);
    }
}
static void                       harness_global_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener harness_registry = {harness_global, harness_global_remove};

static inline bool app_open(App *a)
{
    a->dpy = wl_display_connect(nullptr);
    if (!a->dpy) return false;
    wl_registry *r = wl_display_get_registry(a->dpy);
    wl_registry_add_listener(r, &harness_registry, a);
    return wl_display_roundtrip(a->dpy) >= 0 && a->comp && a->shm && a->sub && a->wm;
}

static inline void app_close(App *a)
{
    if (a->dpy) wl_display_disconnect(a->dpy);
    a->dpy = nullptr;
}

// A filled ARGB8888 buffer.
static inline wl_buffer *make_buffer(App *a, int w, int h, uint32_t color)
{
    int stride = w * 4, size = stride * h;
    int fd = memfd_create("buf", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) return nullptr;
    auto *px = (uint32_t *)mmap(nullptr, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px != MAP_FAILED) {
        for (int i = 0; i < w * h; ++i) px[i] = color;
        munmap(px, (size_t)size);
    }
    wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, size);
    wl_buffer   *b    = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return b;
}

// A toplevel, configured and showing a w x h buffer once map_toplevel returns.
struct Toplevel {
    wl_surface   *surf              = nullptr;
    xdg_surface  *xs                = nullptr;
    xdg_toplevel *tl                = nullptr;
    uint32_t      configured_serial = 0;
};

static void harness_xs_configure(void *data, xdg_surface *xs, uint32_t serial)
{
    ((Toplevel *)data)->configured_serial = serial;
    xdg_surface_ack_configure(xs, serial);
}
static const xdg_surface_listener harness_xs_listener = {harness_xs_configure};

static inline bool map_toplevel(App *a, Toplevel *t, int w, int h, const char *title)
{
    t->surf = wl_compositor_create_surface(a->comp);
    t->xs   = xdg_wm_base_get_xdg_surface(a->wm, t->surf);
    t->tl   = xdg_surface_get_toplevel(t->xs);
    xdg_surface_add_listener(t->xs, &harness_xs_listener, t);
    xdg_toplevel_set_title(t->tl, title);
    wl_surface_commit(t->surf);
    wl_display_roundtrip(a->dpy);
    if (!t->configured_serial) return false;
    wl_surface_attach(t->surf, make_buffer(a, w, h, 0xff336699), 0, 0);
    wl_surface_commit(t->surf);
    return wl_display_flush(a->dpy) >= 0;
}

// A protocol error on the connection: its interface and code.
static inline bool app_protocol_error(App *a, const wl_interface *iface, uint32_t code)
{
    wl_display_roundtrip(a->dpy);
    const wl_interface *got_iface = nullptr;
    uint32_t            got_code  = wl_display_get_protocol_error(a->dpy, &got_iface, nullptr);
    return wl_display_get_error(a->dpy) == EPROTO && got_iface == iface && got_code == code;
}

// ---------------------------------------------------------------------------
// Viewer: a raw XWM connection
// ---------------------------------------------------------------------------
struct Msg {
    uint32_t             type = 0;
    std::vector<uint8_t> data;
};

template <typename T> static T payload(const Msg &m)
{
    T t{};
    memcpy(&t, m.data.data(), std::min(sizeof(T), m.data.size()));
    return t;
}

struct Viewer {
    int fd = -1;
};

static inline bool harness_read_full(int fd, void *buf, size_t n, long deadline)
{
    auto *p = (uint8_t *)buf;
    while (n > 0) {
        long left = deadline - now_ms();
        if (left <= 0) return false;
        pollfd pfd{fd, POLLIN, 0};
        if (poll(&pfd, 1, (int)left) <= 0) return false;
        ssize_t r = read(fd, p, n);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        p += r;
        n -= (size_t)r;
    }
    return true;
}

// The next message within timeout_ms, dispatching the app's events (if
// any) meanwhile so it can answer the server.
static inline bool viewer_next(Viewer *v, App *a, Msg *m, int timeout_ms)
{
    long deadline = now_ms() + timeout_ms;
    for (;;) {
        if (a) {
            wl_display_dispatch_pending(a->dpy);
            wl_display_flush(a->dpy);
        }
        long left = deadline - now_ms();
        if (left <= 0) return false;
        pollfd pfd[2] = {{v->fd, POLLIN, 0}, {a ? wl_display_get_fd(a->dpy) : -1, POLLIN, 0}};
        if (poll(pfd, a ? 2 : 1, (int)std::min(left, 50L)) < 0) return false;
        if (a && (pfd[1].revents & POLLIN)) {
            // A readable socket can contain only events for destroyed
            // proxies. wl_display_dispatch would then wait for another
            // event, ignoring both the viewer socket and our deadline.
            if (wl_display_prepare_read(a->dpy) == 0 && wl_display_read_events(a->dpy) < 0)
                a = nullptr;
            if (a && wl_display_dispatch_pending(a->dpy) < 0) a = nullptr;
        }
        if (pfd[0].revents & (POLLIN | POLLHUP)) break;
    }
    xwm_msg_header h;
    if (!harness_read_full(v->fd, &h, sizeof(h), deadline + 2000)) return false;
    m->type = h.msg_type;
    m->data.resize(h.payload_length);
    return h.payload_length == 0 ||
           harness_read_full(v->fd, m->data.data(), h.payload_length, deadline + 2000);
}

// Wait for a message matching pred; others are skipped.
static inline bool viewer_wait(Viewer *v, App *a, const std::function<bool(const Msg &)> &pred,
                               int timeout_ms, Msg *out = nullptr)
{
    long deadline = now_ms() + timeout_ms;
    Msg  m;
    while (now_ms() < deadline) {
        if (!viewer_next(v, a, &m, (int)(deadline - now_ms()))) return false;
        if (pred(m)) {
            if (out) *out = std::move(m);
            return true;
        }
    }
    return false;
}

static inline bool viewer_wait_type(Viewer *v, App *a, uint32_t type, int timeout_ms,
                                    Msg *out = nullptr)
{
    return viewer_wait(v, a, [type](const Msg &m) { return m.type == type; }, timeout_ms, out);
}

static inline bool viewer_send(Viewer *v, uint32_t type, const void *data, uint32_t len)
{
    return xwm_send(v->fd, (xwm_msg_type)type, data, len);
}

// Connect, wait for HELLO and send ATTACH_ACK (at `version`).
static inline bool viewer_connect(Viewer *v, const char *path,
                                  uint32_t version = XWM_PROTOCOL_VERSION)
{
    v->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(v->fd, (sockaddr *)&addr, sizeof(addr)) < 0) return false;
    if (!viewer_wait_type(v, nullptr, XWM_MSG_HELLO, 2000)) return false;
    xwm_attach_ack ack{version};
    return viewer_send(v, XWM_MSG_ATTACH_ACK, &ack, sizeof(ack));
}

static inline void viewer_close(Viewer *v)
{
    if (v->fd >= 0) close(v->fd);
    v->fd = -1;
}
