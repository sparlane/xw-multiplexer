/*
 * test_subsurface: wl_subsurface as an app and a viewer see it.
 *
 *  1. A sub-surface of a mapped toplevel reaches the viewer as a popup-role
 *     surface whose parent is the toplevel, at (0,0).
 *  2. wl_subsurface.set_position is double-buffered: nothing changes on the
 *     sub-surface's own commit; the parent's commit sends POPUP_POSITION.
 *  3. Destroying the wl_subsurface unmaps the surface (SURFACE_DEL), and a
 *     later commit on the bare wl_surface shows nothing.
 *  4. Protocol errors (own connections): a surface as its own parent, and a
 *     parent that is a descendant of the surface (bad_parent); a surface
 *     that already has an xdg_surface (bad_surface).
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_subsurface <viewer-socket-path>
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
#include <functional>
#include <vector>

static int failures = 0;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "test_subsurface: FAIL line %d: ", __LINE__);                          \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

static long now_ms()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

// ---- app
struct App {
    wl_display       *dpy  = nullptr;
    wl_compositor    *comp = nullptr;
    wl_shm           *shm  = nullptr;
    wl_subcompositor *sub  = nullptr;
    xdg_wm_base      *wm   = nullptr;
};

static void ping(void *, xdg_wm_base *b, uint32_t s) { xdg_wm_base_pong(b, s); }
static const xdg_wm_base_listener wm_listener = {ping};

static void reg_global(void *d, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    auto *a = (App *)d;
    if (!strcmp(iface, wl_compositor_interface.name))
        a->comp = (wl_compositor *)wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        a->shm = (wl_shm *)wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_subcompositor_interface.name))
        a->sub = (wl_subcompositor *)wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        a->wm = (xdg_wm_base *)wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(a->wm, &wm_listener, nullptr);
    }
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static bool app_open(App *a)
{
    a->dpy = wl_display_connect(nullptr);
    if (!a->dpy) return false;
    wl_registry *r = wl_display_get_registry(a->dpy);
    wl_registry_add_listener(r, &reg_listener, a);
    return wl_display_roundtrip(a->dpy) >= 0 && a->comp && a->shm && a->sub && a->wm;
}

static wl_buffer *make_buffer(App *a, int w, int h, uint32_t color)
{
    int stride = w * 4, size = stride * h;
    int fd = memfd_create("buf", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) return nullptr;
    auto *px = (uint32_t *)mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    for (int i = 0; i < w * h; ++i) px[i] = color;
    munmap(px, size);
    wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, size);
    wl_buffer   *b    = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return b;
}

static uint32_t cfg_serial = 0;
static void     xs_configure(void *, xdg_surface *xs, uint32_t serial)
{
    cfg_serial = serial;
    xdg_surface_ack_configure(xs, serial);
}
static const xdg_surface_listener xs_listener = {xs_configure};

// ---- viewer
static int viewer_fd = -1;

struct Msg {
    uint32_t             type = 0;
    std::vector<uint8_t> data;
};

static bool read_full(int fd, void *buf, size_t n, long deadline)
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

// Next message within timeout_ms, pumping the app's events meanwhile.
static bool viewer_next(App *a, Msg *m, int timeout_ms)
{
    long deadline = now_ms() + timeout_ms;
    for (;;) {
        if (a) {
            wl_display_flush(a->dpy);
            wl_display_dispatch_pending(a->dpy);
        }
        long left = deadline - now_ms();
        if (left <= 0) return false;
        pollfd pfd[2] = {{viewer_fd, POLLIN, 0}, {a ? wl_display_get_fd(a->dpy) : -1, POLLIN, 0}};
        if (poll(pfd, a ? 2 : 1, (int)std::min(left, 50L)) < 0) return false;
        if (a && (pfd[1].revents & POLLIN)) wl_display_dispatch(a->dpy);
        if (pfd[0].revents & POLLIN) break;
    }
    xwm_msg_header h;
    if (!read_full(viewer_fd, &h, sizeof(h), deadline + 1000)) return false;
    m->type = h.msg_type;
    m->data.resize(h.payload_length);
    return h.payload_length == 0 ||
           read_full(viewer_fd, m->data.data(), h.payload_length, deadline + 1000);
}

// Wait for a message matching pred (others are skipped).
static bool viewer_wait(App *a, const std::function<bool(const Msg &)> &pred, int timeout_ms,
                        Msg *out = nullptr)
{
    long deadline = now_ms() + timeout_ms;
    Msg  m;
    while (now_ms() < deadline) {
        if (!viewer_next(a, &m, (int)(deadline - now_ms()))) return false;
        if (pred(m)) {
            if (out) *out = m;
            return true;
        }
    }
    return false;
}

template <typename T> static T payload(const Msg &m)
{
    T t{};
    memcpy(&t, m.data.data(), std::min(sizeof(T), m.data.size()));
    return t;
}

static bool viewer_connect(const char *path)
{
    viewer_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(viewer_fd, (sockaddr *)&addr, sizeof(addr)) < 0) return false;
    Msg m;
    if (!viewer_wait(nullptr, [](const Msg &x) { return x.type == XWM_MSG_HELLO; }, 2000, &m))
        return false;
    xwm_msg_header ack{XWM_MSG_ATTACH_ACK, 0};
    return write(viewer_fd, &ack, sizeof(ack)) == (ssize_t)sizeof(ack);
}

// A protocol error on the given connection: its interface and code.
static void expect_error(App *a, const wl_interface *iface, uint32_t code, const char *what)
{
    wl_display_roundtrip(a->dpy);
    const wl_interface *got_iface = nullptr;
    uint32_t            got_code  = wl_display_get_protocol_error(a->dpy, &got_iface, nullptr);
    CHECK(wl_display_get_error(a->dpy) == EPROTO && got_iface == iface && got_code == code,
          "%s: expected %s error %u, got %s %u", what, iface->name, code,
          got_iface ? got_iface->name : "none", got_code);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    CHECK(viewer_connect(argv[1]), "viewer connect");

    App a;
    if (!app_open(&a)) {
        fprintf(stderr, "test_subsurface: can't connect the app\n");
        return 1;
    }

    // A mapped toplevel
    wl_surface   *top = wl_compositor_create_surface(a.comp);
    xdg_surface  *xs  = xdg_wm_base_get_xdg_surface(a.wm, top);
    xdg_toplevel *tl  = xdg_surface_get_toplevel(xs);
    xdg_surface_add_listener(xs, &xs_listener, nullptr);
    xdg_toplevel_set_title(tl, "subsurface");
    wl_surface_commit(top);
    wl_display_roundtrip(a.dpy);
    CHECK(cfg_serial != 0, "toplevel configured");
    wl_surface_attach(top, make_buffer(&a, 100, 80, 0xff0000ff), 0, 0);
    wl_surface_commit(top);
    Msg      m;
    uint32_t top_id = 0;
    CHECK(viewer_wait(
              &a, [](const Msg &x) { return x.type == XWM_MSG_SURFACE_NEW; }, 2000, &m),
          "toplevel SURFACE_NEW");
    top_id = payload<xwm_surface_new>(m).surface_id;

    // 1. Sub-surface: announced with the toplevel as its parent, at (0,0)
    wl_surface    *child = wl_compositor_create_surface(a.comp);
    wl_subsurface *ss    = wl_subcompositor_get_subsurface(a.sub, child, top);
    wl_subsurface_set_desync(ss);
    wl_surface_attach(child, make_buffer(&a, 20, 10, 0xff00ff00), 0, 0);
    wl_surface_commit(child);
    wl_surface_commit(top);
    CHECK(viewer_wait(
              &a, [](const Msg &x) { return x.type == XWM_MSG_SURFACE_NEW; }, 2000, &m),
          "sub-surface SURFACE_NEW");
    auto sn = payload<xwm_surface_new>(m);
    CHECK(sn.role == XWM_SURFACE_ROLE_POPUP && sn.parent_id == top_id && sn.popup_x == 0 &&
              sn.popup_y == 0,
          "sub-surface announced as role %u parent %u at %d,%d (want 2, %u, 0,0)", sn.role,
          sn.parent_id, sn.popup_x, sn.popup_y, top_id);
    const uint32_t child_id = sn.surface_id;

    // 2. set_position waits for the parent's commit
    auto is_pos = [&](const Msg &x) {
        return x.type == XWM_MSG_POPUP_POSITION &&
               payload<xwm_popup_position>(x).surface_id == child_id;
    };
    wl_subsurface_set_position(ss, 20, 30);
    wl_surface_commit(child);
    CHECK(!viewer_wait(&a, is_pos, 300), "POPUP_POSITION before the parent's commit");
    wl_surface_commit(top);
    CHECK(viewer_wait(&a, is_pos, 2000, &m), "POPUP_POSITION after the parent's commit");
    auto pp = payload<xwm_popup_position>(m);
    CHECK(pp.x == 20 && pp.y == 30, "position %d,%d (want 20,30)", pp.x, pp.y);
    // Setting the same position again sends nothing
    wl_subsurface_set_position(ss, 20, 30);
    wl_surface_commit(top);
    CHECK(!viewer_wait(&a, is_pos, 300), "POPUP_POSITION for an unchanged position");

    // 3. Destroying the wl_subsurface unmaps the surface
    wl_subsurface_destroy(ss);
    CHECK(viewer_wait(
              &a,
              [&](const Msg &x) {
                  return x.type == XWM_MSG_SURFACE_DEL &&
                         payload<xwm_surface_del>(x).surface_id == child_id;
              },
              2000),
          "SURFACE_DEL when the wl_subsurface is destroyed");
    wl_surface_attach(child, make_buffer(&a, 20, 10, 0xffffffff), 0, 0);
    wl_surface_commit(child);
    CHECK(!viewer_wait(
              &a,
              [&](const Msg &x) {
                  return x.type == XWM_MSG_SURFACE_NEW &&
                         payload<xwm_surface_new>(x).surface_id == child_id;
              },
              300),
          "a role-less surface reappeared after its commit");
    wl_display_disconnect(a.dpy);

    // 4. Protocol errors
    {
        App e;
        CHECK(app_open(&e), "connect");
        wl_surface *s = wl_compositor_create_surface(e.comp);
        wl_subcompositor_get_subsurface(e.sub, s, s);
        expect_error(&e, &wl_subcompositor_interface, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                     "own parent");
        wl_display_disconnect(e.dpy);
    }
    {
        App e;
        CHECK(app_open(&e), "connect");
        wl_surface *s1 = wl_compositor_create_surface(e.comp);
        wl_surface *s2 = wl_compositor_create_surface(e.comp);
        wl_surface *s3 = wl_compositor_create_surface(e.comp);
        wl_subcompositor_get_subsurface(e.sub, s2, s1); // s1 > s2
        wl_subcompositor_get_subsurface(e.sub, s3, s2); // s1 > s2 > s3
        wl_subcompositor_get_subsurface(e.sub, s1, s3); // cycle
        expect_error(&e, &wl_subcompositor_interface, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                     "descendant as parent");
        wl_display_disconnect(e.dpy);
    }
    {
        App e;
        CHECK(app_open(&e), "connect");
        wl_surface *s1 = wl_compositor_create_surface(e.comp);
        wl_surface *s2 = wl_compositor_create_surface(e.comp);
        xdg_wm_base_get_xdg_surface(e.wm, s2);
        wl_subcompositor_get_subsurface(e.sub, s2, s1);
        expect_error(&e, &wl_subcompositor_interface, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                     "surface with an xdg_surface");
        wl_display_disconnect(e.dpy);
    }

    close(viewer_fd);
    if (failures) return 1;
    printf("test_subsurface: OK\n");
    return 0;
}
