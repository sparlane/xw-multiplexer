/*
 * test_popup: xdg_popup placement as an app and a viewer see it.
 *
 * The viewer reports an 800x600 output.  The app maps a toplevel whose window
 * geometry starts at (10,10) (a client-side shadow), then:
 *
 *  1. Popup A, anchored below (620,30 30x20): configure is 620,50 100x80,
 *     relative to the parent's window geometry, and the viewer is told the
 *     same position (its image of the parent is cropped to that geometry, so
 *     no further shift by the geometry offset).
 *  2. Popup B, a submenu of A anchored at A's right edge with flip_x: in A's
 *     coordinates it would span 100..200, which fits A's own size but is
 *     720..820 on the output, past its right edge.  The constraint area must
 *     account for A's position, so B flips to the left: x = -10.  The
 *     viewer gets B with parent A.
 *  3. xdg_popup.reposition of A: repositioned(token), a new configure, and a
 *     POPUP_POSITION for the viewer.
 *  4. Protocol errors (separate connections): get_popup with a positioner
 *     without an anchor rect (xdg_wm_base.invalid_positioner), and a
 *     zero-sized xdg_positioner.set_size (xdg_positioner.invalid_input).
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_popup <viewer-socket-path>
 */
#include "../common/wire.hpp"
#include "../xdg-shell-client.h"
#include <wayland-client.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <functional>
#include <map>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "test_popup: FAIL line %d: ", __LINE__);                               \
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
struct Conn {
    wl_display    *dpy        = nullptr;
    wl_compositor *compositor = nullptr;
    wl_shm        *shm        = nullptr;
    xdg_wm_base   *wm_base    = nullptr;
    wl_output     *output     = nullptr;
    int32_t        mode_w = 0, mode_h = 0;
};

struct Popup {
    wl_surface  *surf       = nullptr;
    xdg_surface *xs         = nullptr;
    xdg_popup   *popup      = nullptr;
    wl_buffer   *buf        = nullptr;
    int          configures = 0; // xdg_surface.configure count
    int32_t      x = 0, y = 0, w = 0, h = 0;
    uint32_t     repositioned     = 0; // last token
    bool         got_repositioned = false;
    uint32_t     id               = 0; // as the viewer knows it
};

static void ping(void *, xdg_wm_base *b, uint32_t s) { xdg_wm_base_pong(b, s); }
static const xdg_wm_base_listener wm_listener = {ping};

static void out_geometry(void *, wl_output *, int32_t, int32_t, int32_t, int32_t, int32_t,
                         const char *, const char *, int32_t)
{
}
static void out_mode(void *d, wl_output *, uint32_t flags, int32_t w, int32_t h, int32_t)
{
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    ((Conn *)d)->mode_w = w;
    ((Conn *)d)->mode_h = h;
}
static void                     out_done(void *, wl_output *) {}
static void                     out_scale(void *, wl_output *, int32_t) {}
static const wl_output_listener out_listener = {out_geometry, out_mode, out_done, out_scale};

static void reg_global(void *d, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    auto *c = (Conn *)d;
    if (!strcmp(iface, wl_compositor_interface.name))
        c->compositor = (wl_compositor *)wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        c->shm = (wl_shm *)wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        c->wm_base = (xdg_wm_base *)wl_registry_bind(r, name, &xdg_wm_base_interface, 3);
        xdg_wm_base_add_listener(c->wm_base, &wm_listener, nullptr);
    } else if (!strcmp(iface, wl_output_interface.name) && !c->output) {
        c->output = (wl_output *)wl_registry_bind(r, name, &wl_output_interface, 2);
        wl_output_add_listener(c->output, &out_listener, c);
    }
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static bool conn_start(Conn &c)
{
    c.dpy = wl_display_connect(nullptr);
    if (!c.dpy) return false;
    wl_registry *reg = wl_display_get_registry(c.dpy);
    wl_registry_add_listener(reg, &reg_listener, &c);
    wl_display_roundtrip(c.dpy);
    wl_display_roundtrip(c.dpy);
    return c.compositor && c.shm && c.wm_base && c.output;
}

static Conn app;

static bool wait_for(const std::function<bool()> &pred, int timeout_ms = 2000)
{
    long until = now_ms() + timeout_ms;
    for (;;) {
        wl_display_flush(app.dpy);
        pollfd p{wl_display_get_fd(app.dpy), POLLIN, 0};
        if (poll(&p, 1, 5) > 0) {
            if (wl_display_dispatch(app.dpy) < 0) return false;
        } else {
            wl_display_dispatch_pending(app.dpy);
        }
        if (pred()) return true;
        if (now_ms() >= until) return false;
    }
}

static wl_buffer *make_buffer(int w, int h)
{
    size_t size = (size_t)w * h * 4;
    int    fd   = memfd_create("test-popup", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)size) < 0) {
        if (fd >= 0) close(fd);
        return nullptr;
    }
    wl_shm_pool *pool = wl_shm_create_pool(app.shm, fd, (int32_t)size);
    wl_buffer   *buf  = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

// toplevel
static bool tl_configured = false;
static void tl_xs_configure(void *, xdg_surface *s, uint32_t serial)
{
    tl_configured = true;
    xdg_surface_ack_configure(s, serial);
}
static const xdg_surface_listener tl_xs_listener = {tl_xs_configure};
static void tl_configure(void *, xdg_toplevel *, int32_t, int32_t, wl_array *) {}
static void tl_close(void *, xdg_toplevel *) {}
static const xdg_toplevel_listener tl_listener = {tl_configure, tl_close, nullptr, nullptr};

// popups
static void pop_xs_configure(void *d, xdg_surface *s, uint32_t serial)
{
    ((Popup *)d)->configures++;
    xdg_surface_ack_configure(s, serial);
}
static const xdg_surface_listener pop_xs_listener = {pop_xs_configure};
static void pop_configure(void *d, xdg_popup *, int32_t x, int32_t y, int32_t w, int32_t h)
{
    auto *p = (Popup *)d;
    p->x = x, p->y = y, p->w = w, p->h = h;
}
static void pop_done(void *, xdg_popup *) {}
static void pop_repositioned(void *d, xdg_popup *, uint32_t token)
{
    ((Popup *)d)->repositioned     = token;
    ((Popup *)d)->got_repositioned = true;
}
static const xdg_popup_listener pop_listener = {pop_configure, pop_done, pop_repositioned};

static xdg_positioner *menu_positioner(int32_t ax, int32_t ay, int32_t aw, int32_t ah,
                                       uint32_t anchor, uint32_t gravity, uint32_t adjust)
{
    xdg_positioner *p = xdg_wm_base_create_positioner(app.wm_base);
    xdg_positioner_set_size(p, 100, 80);
    xdg_positioner_set_anchor_rect(p, ax, ay, aw, ah);
    xdg_positioner_set_anchor(p, anchor);
    xdg_positioner_set_gravity(p, gravity);
    xdg_positioner_set_constraint_adjustment(p, adjust);
    return p;
}

static void popup_open(Popup &p, xdg_surface *parent, xdg_positioner *pos)
{
    p.surf = wl_compositor_create_surface(app.compositor);
    p.xs   = xdg_wm_base_get_xdg_surface(app.wm_base, p.surf);
    xdg_surface_add_listener(p.xs, &pop_xs_listener, &p);
    p.popup = xdg_surface_get_popup(p.xs, parent, pos);
    xdg_popup_add_listener(p.popup, &pop_listener, &p);
    wl_surface_commit(p.surf);
    wait_for([&] { return p.configures > 0; });
    p.buf = make_buffer(100, 80);
    wl_surface_attach(p.surf, p.buf, 0, 0);
    wl_surface_damage_buffer(p.surf, 0, 0, 100, 80);
    wl_surface_commit(p.surf);
    wl_display_roundtrip(app.dpy);
}

// ---- viewer
struct SurfInfo {
    uint32_t role = 0, parent = 0;
    int32_t  x = 0, y = 0;
};
static int                             vfd = -1;
static std::vector<uint8_t>            vin;
static std::map<std::string, uint32_t> id_by_app;
static std::map<uint32_t, SurfInfo>    surfs;     // from SURFACE_NEW
static std::vector<xwm_popup_position> positions; // POPUP_POSITION messages

static void viewer_pump()
{
    for (;;) {
        uint8_t b[65536];
        ssize_t n = recv(vfd, b, sizeof(b), MSG_DONTWAIT);
        if (n <= 0) break;
        vin.insert(vin.end(), b, b + n);
    }
    size_t off = 0;
    while (vin.size() - off >= sizeof(xwm_msg_header)) {
        xwm_msg_header h;
        memcpy(&h, vin.data() + off, sizeof(h));
        if (vin.size() - off - sizeof(h) < h.payload_length) break;
        const uint8_t *pl = vin.data() + off + sizeof(h);
        if (h.msg_type == XWM_MSG_SURFACE_APP_ID &&
            h.payload_length >= sizeof(xwm_surface_app_id)) {
            xwm_surface_app_id sa;
            memcpy(&sa, pl, sizeof(sa));
            sa.app_id[sizeof(sa.app_id) - 1] = '\0';
            id_by_app[sa.app_id]             = sa.surface_id;
        } else if (h.msg_type == XWM_MSG_SURFACE_NEW &&
                   h.payload_length >= sizeof(xwm_surface_new)) {
            xwm_surface_new sn;
            memcpy(&sn, pl, sizeof(sn));
            surfs[sn.surface_id] = {sn.role, sn.parent_id, sn.popup_x, sn.popup_y};
        } else if (h.msg_type == XWM_MSG_POPUP_POSITION &&
                   h.payload_length >= sizeof(xwm_popup_position)) {
            xwm_popup_position pp;
            memcpy(&pp, pl, sizeof(pp));
            positions.push_back(pp);
        }
        off += sizeof(h) + h.payload_length;
    }
    vin.erase(vin.begin(), vin.begin() + (ptrdiff_t)off);
}

// Wait (pumping both the app and the viewer) for pred().
static bool viewer_wait(const std::function<bool()> &pred, int timeout_ms = 2000)
{
    return wait_for(
        [&] {
            viewer_pump();
            return pred();
        },
        timeout_ms);
}

// The popup whose SURFACE_NEW names `parent`; 0 if none (yet).
static uint32_t popup_of(uint32_t parent)
{
    for (auto &[id, s] : surfs)
        if (s.role == XWM_SURFACE_ROLE_POPUP && s.parent == parent) return id;
    return 0;
}

// A fresh connection that is expected to be killed with a protocol error.
static void expect_protocol_error(const char *what, const std::function<void(Conn &)> &provoke,
                                  const wl_interface *iface, uint32_t code)
{
    Conn c;
    if (!conn_start(c)) {
        CHECK(false, "%s: connection setup failed", what);
        return;
    }
    provoke(c);
    wl_display_roundtrip(c.dpy);
    int err = wl_display_get_error(c.dpy);
    CHECK(err == EPROTO, "%s: no protocol error (error %d)", what, err);
    if (err == EPROTO) {
        const wl_interface *got_iface = nullptr;
        uint32_t            got_code  = wl_display_get_protocol_error(c.dpy, &got_iface, nullptr);
        CHECK(got_iface == iface && got_code == code, "%s: error %s.%u, want %s.%u", what,
              got_iface ? got_iface->name : "?", got_code, iface->name, code);
    }
    wl_display_disconnect(c.dpy);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: test_popup <viewer-sock>\n");
        return 2;
    }
    alarm(30);

    vfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", argv[1]);
    if (vfd < 0 || connect(vfd, (sockaddr *)&addr, sizeof(addr)) < 0) return 1;
    xwm_msg_header ack{XWM_MSG_ATTACH_ACK, 0};
    write_all(vfd, &ack, sizeof(ack));
    xwm_viewer_output o{};
    o.width = 800, o.height = 600, o.refresh_mhz = 60000, o.scale = 1;
    xwm_send(vfd, XWM_MSG_VIEWER_OUTPUT, &o, sizeof(o));

    if (!conn_start(app)) {
        fprintf(stderr, "test_popup: app setup failed\n");
        return 1;
    }
    // The constraint area is the (primary) viewer's output.
    if (!wait_for([] { return app.mode_w == 800 && app.mode_h == 600; })) {
        fprintf(stderr, "test_popup: output is %dx%d, not the viewer's 800x600\n", app.mode_w,
                app.mode_h);
        return 1;
    }

    // ---- toplevel with a shadow: window geometry at (10,10)
    wl_surface   *tsurf = wl_compositor_create_surface(app.compositor);
    xdg_surface  *txs   = xdg_wm_base_get_xdg_surface(app.wm_base, tsurf);
    xdg_toplevel *tl    = xdg_surface_get_toplevel(txs);
    xdg_surface_add_listener(txs, &tl_xs_listener, nullptr);
    xdg_toplevel_add_listener(tl, &tl_listener, nullptr);
    xdg_toplevel_set_app_id(tl, "popup-test");
    xdg_surface_set_window_geometry(txs, 10, 10, 180, 130);
    wl_surface_commit(tsurf);
    wait_for([] { return tl_configured; });
    wl_buffer *tbuf = make_buffer(200, 150);
    wl_surface_attach(tsurf, tbuf, 0, 0);
    wl_surface_damage_buffer(tsurf, 0, 0, 200, 150);
    wl_surface_commit(tsurf);
    if (!viewer_wait([] { return id_by_app.count("popup-test") > 0; })) {
        fprintf(stderr, "test_popup: viewer never saw the toplevel\n");
        return 1;
    }
    uint32_t tl_id = id_by_app["popup-test"];

    const uint32_t BL = XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    const uint32_t BR = XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;

    // ---- 1. popup A: configure and viewer position agree, no geometry shift
    Popup           a;
    xdg_positioner *pa = menu_positioner(620, 30, 30, 20, BL, BR, 0);
    popup_open(a, txs, pa);
    CHECK(a.x == 620 && a.y == 50 && a.w == 100 && a.h == 80, "A configured %d,%d %dx%d", a.x, a.y,
          a.w, a.h);
    CHECK(viewer_wait([&] { return popup_of(tl_id) != 0; }), "viewer never saw popup A");
    a.id = popup_of(tl_id);
    if (a.id) {
        CHECK(surfs[a.id].x == 620 && surfs[a.id].y == 50,
              "viewer has A at %d,%d, want 620,50 (relative to the parent's window geometry)",
              surfs[a.id].x, surfs[a.id].y);
    }

    // ---- 2. popup B: submenu at A's right edge, flipped by the output edge
    Popup           b;
    xdg_positioner *pb = menu_positioner(90, 0, 10, 20, XDG_POSITIONER_ANCHOR_TOP_RIGHT, BR,
                                         XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X);
    popup_open(b, a.xs, pb);
    CHECK(b.x == -10 && b.y == 0, "B configured at %d,%d, want -10,0 (flipped: A is at x=620)", b.x,
          b.y);
    CHECK(viewer_wait([&] { return a.id && popup_of(a.id) != 0; }),
          "viewer never saw popup B with parent A");
    b.id = a.id ? popup_of(a.id) : 0;
    if (b.id)
        CHECK(surfs[b.id].x == -10 && surfs[b.id].y == 0, "viewer has B at %d,%d", surfs[b.id].x,
              surfs[b.id].y);

    // ---- 3. reposition A
    xdg_positioner *pa2    = menu_positioner(20, 30, 30, 20, BL, BR, 0);
    int             before = a.configures;
    xdg_popup_reposition(a.popup, pa2, 7);
    CHECK(wait_for([&] { return a.configures > before; }), "no configure after reposition");
    CHECK(a.got_repositioned && a.repositioned == 7, "repositioned token %u (got: %d)",
          a.repositioned, a.got_repositioned);
    CHECK(a.x == 20 && a.y == 50, "A repositioned to %d,%d, want 20,50", a.x, a.y);
    CHECK(viewer_wait([&] {
              for (auto &p : positions)
                  if (p.surface_id == a.id && p.x == 20 && p.y == 50) return true;
              return false;
          }),
          "viewer got no POPUP_POSITION 20,50 for A");

    xdg_popup_destroy(b.popup);
    xdg_surface_destroy(b.xs);
    wl_surface_destroy(b.surf);
    xdg_popup_destroy(a.popup);
    xdg_surface_destroy(a.xs);
    wl_surface_destroy(a.surf);
    xdg_positioner_destroy(pa);
    xdg_positioner_destroy(pa2);
    xdg_positioner_destroy(pb);
    wl_display_roundtrip(app.dpy);

    // ---- 4. protocol errors
    expect_protocol_error(
        "positioner without anchor rect",
        [&](Conn &c) {
            wl_surface     *ps  = wl_compositor_create_surface(c.compositor);
            xdg_surface    *pxs = xdg_wm_base_get_xdg_surface(c.wm_base, ps);
            xdg_positioner *p   = xdg_wm_base_create_positioner(c.wm_base);
            xdg_positioner_set_size(p, 50, 50);
            xdg_surface_get_popup(pxs, nullptr, p);
        },
        &xdg_wm_base_interface, XDG_WM_BASE_ERROR_INVALID_POSITIONER);
    expect_protocol_error(
        "zero-sized positioner",
        [&](Conn &c) {
            xdg_positioner *p = xdg_wm_base_create_positioner(c.wm_base);
            xdg_positioner_set_size(p, 0, 10);
        },
        &xdg_positioner_interface, XDG_POSITIONER_ERROR_INVALID_INPUT);

    // The app's connection is unaffected.
    CHECK(wl_display_roundtrip(app.dpy) >= 0, "app connection broken");

    xdg_toplevel_destroy(tl);
    xdg_surface_destroy(txs);
    wl_surface_destroy(tsurf);
    wl_buffer_destroy(tbuf);
    wl_display_roundtrip(app.dpy);
    wl_display_disconnect(app.dpy);
    close(vfd);

    if (failures) {
        fprintf(stderr, "test_popup: FAIL (%d)\n", failures);
        return 1;
    }
    printf("test_popup: OK\n");
    return 0;
}
