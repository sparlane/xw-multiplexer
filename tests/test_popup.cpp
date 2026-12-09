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
 *  4. A parent whose window geometry starts left of its buffer (-10,20):
 *     the viewer gets the popup relative to the parent's image as cropped
 *     (x clamped to 0), not to the geometry.
 *  5. A popup dismissed before its first commit doesn't appear when its
 *     wl_surface is committed later.
 *  6. A reactive popup is re-placed (and reconfigured) when the output
 *     shrinks; a non-reactive one isn't.
 *  6a. A reactive submenu follows its parent menu: when the parent is
 *     repositioned to the right edge, the submenu (flip_x) no longer fits
 *     on the right and is reconfigured on the left.
 *  6b. xdg_popup.grab with a serial the app was never sent: popup_done.
 *  8. With a placing viewer (the primary viewer's real compositor): the
 *     POPUP_PLACE request comes after the initial commit, with the grab
 *     flag and the anchor rect in the parent image's coordinates; there's
 *     no configure until the viewer answers (a non-primary viewer's answer
 *     is ignored); the answer is converted to geometry coordinates;
 *     reposition goes through the viewer too; stale answers are ignored,
 *     unsolicited updates applied; POPUP_DONE dismisses the popup; a viewer
 *     that doesn't answer gets the server's placement after a timeout.
 *  7. Protocol errors (separate connections): get_popup with a positioner
 *     without an anchor rect (xdg_wm_base.invalid_positioner), a popup that
 *     is its own parent (invalid_popup_parent), and a zero-sized
 *     xdg_positioner.set_size (xdg_positioner.invalid_input).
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
    wl_seat       *seat       = nullptr;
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
    bool         done             = false; // popup_done received
    int          dones            = 0;     // popup_done count
    uint32_t     id               = 0;     // as the viewer knows it
};

static uint32_t ptr_enter_serial = 0;
static void     p_enter(void *, wl_pointer *, uint32_t serial, wl_surface *, wl_fixed_t, wl_fixed_t)
{
    ptr_enter_serial = serial;
}
static void     p_leave(void *, wl_pointer *, uint32_t, wl_surface *) {}
static void     p_motion(void *, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t) {}
static uint32_t ptr_press_serial = 0;
static void     p_button(void *, wl_pointer *, uint32_t serial, uint32_t, uint32_t, uint32_t st)
{
    if (st == WL_POINTER_BUTTON_STATE_PRESSED) ptr_press_serial = serial;
}
static void                      p_axis(void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {}
static const wl_pointer_listener p_listener = {p_enter, p_leave, p_motion, p_button, p_axis};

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
    } else if (!strcmp(iface, wl_seat_interface.name) && !c->seat) {
        c->seat = (wl_seat *)wl_registry_bind(r, name, &wl_seat_interface, 1);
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
static void pop_done(void *d, xdg_popup *)
{
    ((Popup *)d)->done = true;
    ((Popup *)d)->dones++;
}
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
// POPUP_PLACE requests.  The fake viewer declines them at once by default
// (so the server places popups, as tested in steps 1-7); step 8 answers
// them itself, or ignores them.
enum class PlaceMode { decline, manual, ignore };
static PlaceMode                    place_mode = PlaceMode::decline;
static std::vector<xwm_popup_place> place_reqs;
static std::vector<uint32_t>        abandons; // POPUP_ABANDON surface ids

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
        } else if (h.msg_type == XWM_MSG_POPUP_ABANDON &&
                   h.payload_length >= sizeof(xwm_popup_abandon)) {
            xwm_popup_abandon ab;
            memcpy(&ab, pl, sizeof(ab));
            abandons.push_back(ab.surface_id);
        } else if (h.msg_type == XWM_MSG_POPUP_PLACE &&
                   h.payload_length >= sizeof(xwm_popup_place)) {
            xwm_popup_place pr;
            memcpy(&pr, pl, sizeof(pr));
            place_reqs.push_back(pr);
            if (place_mode == PlaceMode::decline) {
                xwm_popup_placed d{};
                d.surface_id = pr.surface_id;
                d.token      = pr.token;
                d.status     = XWM_POPUP_PLACED_DECLINED;
                xwm_send(vfd, XWM_MSG_POPUP_PLACED, &d, sizeof(d));
            }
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

    // ---- 4. a parent whose window geometry starts left of its buffer: the
    // viewer's image of it is cropped from x=0 (clamped), so the popup sits
    // 10 left of the configure position there; y is cropped at 20 as asked.
    {
        wl_surface   *s2 = wl_compositor_create_surface(app.compositor);
        xdg_surface  *x2 = xdg_wm_base_get_xdg_surface(app.wm_base, s2);
        xdg_toplevel *t2 = xdg_surface_get_toplevel(x2);
        tl_configured    = false;
        xdg_surface_add_listener(x2, &tl_xs_listener, nullptr);
        xdg_toplevel_add_listener(t2, &tl_listener, nullptr);
        xdg_toplevel_set_app_id(t2, "popup-test-2");
        xdg_surface_set_window_geometry(x2, -10, 20, 180, 130);
        wl_surface_commit(s2);
        wait_for([] { return tl_configured; });
        wl_buffer *b2 = make_buffer(200, 150);
        wl_surface_attach(s2, b2, 0, 0);
        wl_surface_damage_buffer(s2, 0, 0, 200, 150);
        wl_surface_commit(s2);
        CHECK(viewer_wait([] { return id_by_app.count("popup-test-2") > 0; }),
              "viewer never saw the second toplevel");
        uint32_t        t2_id = id_by_app["popup-test-2"];
        Popup           e;
        xdg_positioner *pe = menu_positioner(20, 30, 30, 20, BL, BR, 0);
        popup_open(e, x2, pe);
        CHECK(e.x == 20 && e.y == 50, "E configured at %d,%d", e.x, e.y);
        CHECK(viewer_wait([&] { return popup_of(t2_id) != 0; }), "viewer never saw popup E");
        if (uint32_t eid = popup_of(t2_id))
            CHECK(surfs[eid].x == 10 && surfs[eid].y == 50,
                  "viewer has E at %d,%d, want 10,50 (relative to the cropped image)", surfs[eid].x,
                  surfs[eid].y);
        xdg_popup_destroy(e.popup);
        xdg_surface_destroy(e.xs);
        wl_surface_destroy(e.surf);
        xdg_positioner_destroy(pe);
        xdg_toplevel_destroy(t2);
        xdg_surface_destroy(x2);
        wl_surface_destroy(s2);
        wl_buffer_destroy(b2);
        wl_display_roundtrip(app.dpy);
    }

    // ---- 5. a popup dismissed before its first commit doesn't show up when
    // its (kept) wl_surface is committed later
    {
        auto popups_of_tl = [&] {
            int n = 0;
            for (auto &[id, si] : surfs)
                n += si.role == XWM_SURFACE_ROLE_POPUP && si.parent == tl_id;
            return n;
        };
        viewer_pump();
        int             shown_before = popups_of_tl();
        Popup           f;
        xdg_positioner *pf = menu_positioner(20, 30, 30, 20, BL, BR, 0);
        f.surf             = wl_compositor_create_surface(app.compositor);
        f.xs               = xdg_wm_base_get_xdg_surface(app.wm_base, f.surf);
        xdg_surface_add_listener(f.xs, &pop_xs_listener, &f);
        f.popup = xdg_surface_get_popup(f.xs, txs, pf);
        xdg_popup_add_listener(f.popup, &pop_listener, &f);
        wl_surface_commit(f.surf);
        wait_for([&] { return f.configures > 0; });
        xdg_popup_destroy(f.popup);
        xdg_surface_destroy(f.xs);
        f.buf = make_buffer(100, 80);
        wl_surface_attach(f.surf, f.buf, 0, 0);
        wl_surface_damage_buffer(f.surf, 0, 0, 100, 80);
        wl_surface_commit(f.surf);
        viewer_wait([] { return false; }, 300);
        CHECK(popups_of_tl() == shown_before, "a dismissed popup was shown (%d popups, had %d)",
              popups_of_tl(), shown_before);
        wl_surface_destroy(f.surf);
        xdg_positioner_destroy(pf);
    }

    // ---- 6. a reactive popup is re-placed when the output changes: 500..600
    // fits 800 wide; at 560 it flips to 430..530.  A (not reactive) stays.
    {
        Popup           r;
        xdg_positioner *pr =
            menu_positioner(500, 30, 30, 20, BL, BR, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X);
        xdg_positioner_set_reactive(pr);
        popup_open(r, txs, pr);
        CHECK(r.x == 500, "reactive popup configured at x=%d", r.x);
        int r_before = r.configures, a_before = a.configures;
        o.width = 560;
        xwm_send(vfd, XWM_MSG_VIEWER_OUTPUT, &o, sizeof(o));
        CHECK(wait_for([&] { return r.configures > r_before; }),
              "reactive popup not reconfigured on an output change");
        CHECK(r.x == 430 && r.y == 50, "reactive popup re-placed at %d,%d, want 430,50", r.x, r.y);
        CHECK(a.configures == a_before, "non-reactive popup A was reconfigured");
        o.width = 800;
        xwm_send(vfd, XWM_MSG_VIEWER_OUTPUT, &o, sizeof(o));
        wait_for([] { return app.mode_w == 800; });
        xdg_popup_destroy(r.popup);
        xdg_surface_destroy(r.xs);
        wl_surface_destroy(r.surf);
        xdg_positioner_destroy(pr);
    }

    // ---- 6a. a reactive submenu follows its parent: P at 20,50; S at P's
    // right edge (101 in P, 121..221 on the output).  P repositioned to 600
    // puts S at 701..801, past 800: S flips to P's left (0 in P).
    {
        Popup           pm, sm;
        xdg_positioner *pp = menu_positioner(20, 30, 30, 20, BL, BR, 0);
        popup_open(pm, txs, pp);
        CHECK(pm.x == 20, "6a: parent menu at x=%d", pm.x);
        xdg_positioner *ps = menu_positioner(100, 0, 1, 1, XDG_POSITIONER_ANCHOR_TOP_RIGHT,
                                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
                                             XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X);
        xdg_positioner_set_reactive(ps);
        popup_open(sm, pm.xs, ps);
        CHECK(sm.x == 101, "6a: submenu at x=%d, want 101", sm.x);
        const int       sm_before = sm.configures;
        xdg_positioner *pp2       = menu_positioner(600, 30, 30, 20, BL, BR, 0);
        xdg_popup_reposition(pm.popup, pp2, 61);
        CHECK(wait_for([&] { return pm.got_repositioned && pm.x == 600; }),
              "6a: parent menu not repositioned (x=%d)", pm.x);
        CHECK(wait_for([&] { return sm.configures > sm_before; }),
              "6a: the reactive submenu wasn't reconfigured when its parent moved");
        CHECK(sm.x == 0, "6a: submenu re-placed at x=%d, want 0 (flipped)", sm.x);
        xdg_popup_destroy(sm.popup);
        xdg_surface_destroy(sm.xs);
        wl_surface_destroy(sm.surf);
        xdg_popup_destroy(pm.popup);
        xdg_surface_destroy(pm.xs);
        wl_surface_destroy(pm.surf);
        xdg_positioner_destroy(pp);
        xdg_positioner_destroy(pp2);
        xdg_positioner_destroy(ps);
        wl_display_roundtrip(app.dpy);
    }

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

    // ---- 6b. xdg_popup.grab with a serial the app wasn't sent is denied:
    // the popup is dismissed at once
    {
        Popup           g;
        xdg_positioner *pg = menu_positioner(20, 30, 30, 20, BL, BR, 0);
        g.surf             = wl_compositor_create_surface(app.compositor);
        g.xs               = xdg_wm_base_get_xdg_surface(app.wm_base, g.surf);
        xdg_surface_add_listener(g.xs, &pop_xs_listener, &g);
        g.popup = xdg_surface_get_popup(g.xs, txs, pg);
        xdg_popup_add_listener(g.popup, &pop_listener, &g);
        xdg_popup_grab(g.popup, app.seat, 987654);
        wl_surface_commit(g.surf);
        CHECK(wait_for([&] { return g.done; }), "step 6b: denied grab didn't dismiss the popup");
        // ... and the dismissed popup isn't configured (or placed) after its
        // initial commit
        viewer_wait([] { return false; }, 300);
        CHECK(g.configures == 0 && g.dones == 1,
              "step 6b: dismissed popup got %d configures, %d dones", g.configures, g.dones);
        xdg_popup_destroy(g.popup);
        xdg_surface_destroy(g.xs);
        wl_surface_destroy(g.surf);
        xdg_positioner_destroy(pg);
    }

    // ---- 8. placement by the primary viewer's real compositor
    {
        place_mode = PlaceMode::manual;
        // A parent whose geometry starts at (-10,20): image = geometry + (-10, 0)
        wl_surface   *s3 = wl_compositor_create_surface(app.compositor);
        xdg_surface  *x3 = xdg_wm_base_get_xdg_surface(app.wm_base, s3);
        xdg_toplevel *t3 = xdg_surface_get_toplevel(x3);
        tl_configured    = false;
        xdg_surface_add_listener(x3, &tl_xs_listener, nullptr);
        xdg_toplevel_add_listener(t3, &tl_listener, nullptr);
        xdg_toplevel_set_app_id(t3, "popup-test-3");
        xdg_surface_set_window_geometry(x3, -10, 20, 180, 130);
        wl_surface_commit(s3);
        wait_for([] { return tl_configured; });
        wl_buffer *b3 = make_buffer(200, 150);
        wl_surface_attach(s3, b3, 0, 0);
        wl_surface_damage_buffer(s3, 0, 0, 200, 150);
        wl_surface_commit(s3);
        CHECK(viewer_wait([] { return id_by_app.count("popup-test-3") > 0; }),
              "step 8: viewer never saw the third toplevel");
        uint32_t t3_id = id_by_app["popup-test-3"];

        // The pointer enters T3 and clicks, so the app has a serial to grab
        // with (a button press: an enter's serial isn't user input).
        wl_pointer *ptr = wl_seat_get_pointer(app.seat);
        wl_pointer_add_listener(ptr, &p_listener, nullptr);
        wl_display_roundtrip(app.dpy);
        xwm_input_ptr pe{};
        pe.surface_id = t3_id;
        pe.event_type = XWM_PTR_ENTER;
        xwm_send(vfd, XWM_MSG_INPUT_PTR, &pe, sizeof(pe));
        CHECK(wait_for([] { return ptr_enter_serial != 0; }), "step 8: no pointer enter");
        pe.event_type   = XWM_PTR_BUTTON;
        pe.button       = 0x110; // BTN_LEFT
        pe.button_state = WL_POINTER_BUTTON_STATE_PRESSED;
        xwm_send(vfd, XWM_MSG_INPUT_PTR, &pe, sizeof(pe));
        pe.button_state = WL_POINTER_BUTTON_STATE_RELEASED;
        xwm_send(vfd, XWM_MSG_INPUT_PTR, &pe, sizeof(pe));
        CHECK(wait_for([] { return ptr_press_serial != 0; }), "step 8: no button press");

        // a. the request: after the initial commit, with the grab and the
        // anchor rect in the parent image's coordinates; no configure yet
        Popup           p;
        xdg_positioner *pp =
            menu_positioner(20, 30, 30, 20, BL, BR, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X);
        p.surf = wl_compositor_create_surface(app.compositor);
        p.xs   = xdg_wm_base_get_xdg_surface(app.wm_base, p.surf);
        xdg_surface_add_listener(p.xs, &pop_xs_listener, &p);
        p.popup = xdg_surface_get_popup(p.xs, x3, pp);
        xdg_popup_add_listener(p.popup, &pop_listener, &p);
        xdg_popup_grab(p.popup, app.seat, ptr_press_serial);
        place_reqs.clear();
        viewer_wait([] { return false; }, 100);
        CHECK(place_reqs.empty(), "step 8a: POPUP_PLACE before the initial commit");
        wl_surface_commit(p.surf);
        CHECK(viewer_wait([] { return !place_reqs.empty(); }), "step 8a: no POPUP_PLACE");
        xwm_popup_place req = place_reqs.empty() ? xwm_popup_place{} : place_reqs.back();
        CHECK(req.parent_id == t3_id && (req.flags & XWM_POPUP_PLACE_GRAB) &&
                  !(req.flags & XWM_POPUP_PLACE_REPOSITION) && req.width == 100 &&
                  req.height == 80 && req.anchor_x == 10 && req.anchor_y == 30 &&
                  req.anchor_w == 30 && req.anchor_h == 20 && req.anchor == BL &&
                  req.gravity == BR &&
                  req.constraint_adjustment == XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X,
              "step 8a: POPUP_PLACE parent %u flags %u %dx%d anchor %d,%d %dx%d", req.parent_id,
              req.flags, req.width, req.height, req.anchor_x, req.anchor_y, req.anchor_w,
              req.anchor_h);
        viewer_wait([] { return false; }, 100);
        CHECK(p.configures == 0, "step 8a: configured cfg_before the viewer answered");

        // b. a non-primary viewer's answer is ignored
        int v2 = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (v2 >= 0 && connect(v2, (sockaddr *)&addr, sizeof(addr)) == 0) {
            write_all(v2, &ack, sizeof(ack));
            xwm_popup_placed bogus{req.surface_id, req.token, XWM_POPUP_PLACED_OK, 1, 1, 5, 5};
            xwm_send(v2, XWM_MSG_POPUP_PLACED, &bogus, sizeof(bogus));
            viewer_wait([] { return false; }, 100);
            CHECK(p.configures == 0, "step 8b: a non-primary viewer placed the popup");
        }

        // c. the answer, in image coordinates: the app gets it in geometry
        // coordinates (x + 10), with the real compositor's size
        xwm_popup_placed ans{req.surface_id, req.token, XWM_POPUP_PLACED_OK, 50, 60, 90, 70};
        xwm_send(vfd, XWM_MSG_POPUP_PLACED, &ans, sizeof(ans));
        CHECK(wait_for([&] { return p.configures > 0; }), "step 8c: no configure");
        CHECK(p.x == 60 && p.y == 60 && p.w == 90 && p.h == 70,
              "step 8c: configured %d,%d %dx%d, want 60,60 90x70", p.x, p.y, p.w, p.h);
        // ... and viewers are told the viewer's own position
        p.buf = make_buffer(90, 70);
        wl_surface_attach(p.surf, p.buf, 0, 0);
        wl_surface_damage_buffer(p.surf, 0, 0, 90, 70);
        wl_surface_commit(p.surf);
        CHECK(viewer_wait([&] { return popup_of(t3_id) != 0; }), "step 8c: popup not announced");
        if (uint32_t pid = popup_of(t3_id))
            CHECK(surfs[pid].x == 50 && surfs[pid].y == 60, "step 8c: viewer has it at %d,%d",
                  surfs[pid].x, surfs[pid].y);

        // d. reposition goes to the viewer too
        xdg_positioner *pp2 = menu_positioner(40, 30, 30, 20, BL, BR, 0);
        place_reqs.clear();
        int cfg_before = p.configures;
        xdg_popup_reposition(p.popup, pp2, 9);
        CHECK(viewer_wait([] { return !place_reqs.empty(); }), "step 8d: no POPUP_PLACE");
        req = place_reqs.empty() ? xwm_popup_place{} : place_reqs.back();
        CHECK((req.flags & XWM_POPUP_PLACE_REPOSITION) && req.anchor_x == 30,
              "step 8d: reposition request flags %u anchor_x %d", req.flags, req.anchor_x);
        xwm_popup_placed ans2{req.surface_id, req.token, XWM_POPUP_PLACED_OK, 5, 6, 100, 80};
        xwm_send(vfd, XWM_MSG_POPUP_PLACED, &ans2, sizeof(ans2));
        CHECK(wait_for([&] { return p.configures > cfg_before; }), "step 8d: no configure");
        CHECK(p.got_repositioned && p.repositioned == 9 && p.x == 15 && p.y == 6,
              "step 8d: repositioned %u, at %d,%d, want 9 at 15,6", p.repositioned, p.x, p.y);
        CHECK(viewer_wait([&] {
                  for (auto &q : positions)
                      if (q.surface_id == req.surface_id && q.x == 5 && q.y == 6) return true;
                  return false;
              }),
              "step 8d: no POPUP_POSITION 5,6");

        // e. a stale answer (old token) is ignored; an unsolicited update
        // (token 0, the real compositor reconstrained it) is applied
        cfg_before = p.configures;
        xwm_send(vfd, XWM_MSG_POPUP_PLACED, &ans, sizeof(ans));
        viewer_wait([] { return false; }, 100);
        CHECK(p.configures == cfg_before, "step 8e: stale answer applied");
        xwm_popup_placed upd{req.surface_id, 0, XWM_POPUP_PLACED_OK, 7, 8, 100, 80};
        xwm_send(vfd, XWM_MSG_POPUP_PLACED, &upd, sizeof(upd));
        CHECK(wait_for([&] { return p.configures > cfg_before; }) && p.x == 17 && p.y == 8,
              "step 8e: unsolicited update not applied (%d,%d)", p.x, p.y);

        // e2. the answer is converted with the image offset its request was
        // sent with: the parent's geometry moves from x=-10 to -20 (its crop
        // stays at 0) before the viewer answers
        place_reqs.clear();
        xdg_positioner *pp3 = menu_positioner(40, 30, 30, 20, BL, BR, 0);
        xdg_popup_reposition(p.popup, pp3, 10);
        CHECK(viewer_wait([] { return !place_reqs.empty(); }), "step 8e2: no POPUP_PLACE");
        xwm_popup_place req3 = place_reqs.empty() ? xwm_popup_place{} : place_reqs.back();
        xdg_surface_set_window_geometry(x3, -20, 20, 180, 130);
        wl_surface_attach(s3, b3, 0, 0);
        wl_surface_damage_buffer(s3, 0, 0, 200, 150);
        wl_surface_commit(s3);
        wl_display_roundtrip(app.dpy);
        cfg_before = p.configures;
        xwm_popup_placed ans3{req3.surface_id, req3.token, XWM_POPUP_PLACED_OK, 5, 6, 100, 80};
        xwm_send(vfd, XWM_MSG_POPUP_PLACED, &ans3, sizeof(ans3));
        CHECK(wait_for([&] { return p.configures > cfg_before; }) && p.x == 15 && p.y == 6,
              "step 8e2: answer converted to %d,%d, want 15,6 (offset of the request)", p.x, p.y);

        // f. the real compositor dismissed it
        xwm_popup_done dn{req.surface_id};
        xwm_send(vfd, XWM_MSG_POPUP_DONE, &dn, sizeof(dn));
        CHECK(wait_for([&] { return p.done; }), "step 8f: popup_done not forwarded");
        // ... once: a click elsewhere (which also dismisses popups) doesn't
        // send it again
        {
            xwm_input_ptr pc{};
            pc.surface_id   = t3_id;
            pc.event_type   = XWM_PTR_BUTTON;
            pc.button       = 0x110;
            pc.button_state = WL_POINTER_BUTTON_STATE_PRESSED;
            xwm_send(vfd, XWM_MSG_INPUT_PTR, &pc, sizeof(pc));
            pc.button_state = WL_POINTER_BUTTON_STATE_RELEASED;
            xwm_send(vfd, XWM_MSG_INPUT_PTR, &pc, sizeof(pc));
            viewer_wait([] { return false; }, 200);
            CHECK(p.dones == 1, "step 8f: popup_done sent %d times", p.dones);
        }

        // f2. another viewer becomes primary: the popup the old one placed
        // is abandoned (viewers get POPUP_ABANDON and its position)
        if (v2 >= 0) {
            abandons.clear();
            positions.clear();
            xwm_input_key k{};
            k.key   = 30;
            k.state = 1;
            xwm_send(v2, XWM_MSG_INPUT_KEY, &k, sizeof(k));
            k.state = 0;
            xwm_send(v2, XWM_MSG_INPUT_KEY, &k, sizeof(k));
            CHECK(viewer_wait([&] {
                      for (uint32_t ab : abandons)
                          if (ab == req.surface_id) return true;
                      return false;
                  }),
                  "step 8f2: no POPUP_ABANDON after a primary change");
            CHECK(viewer_wait([&] {
                      for (auto &q : positions)
                          if (q.surface_id == req.surface_id) return true;
                      return false;
                  }),
                  "step 8f2: no POPUP_POSITION with the abandon");
            // the first viewer takes primary back for the rest of the test
            xwm_send(vfd, XWM_MSG_INPUT_KEY, &k, sizeof(k));
            viewer_wait([] { return false; }, 100);
        }

        // g. a viewer that doesn't answer: the server places it after a
        // short timeout (no flip needed: 20..120 fits)
        place_mode = PlaceMode::ignore;
        Popup           q;
        xdg_positioner *pq = menu_positioner(20, 30, 30, 20, BL, BR, 0);
        long            t0 = 0;
        q.surf             = wl_compositor_create_surface(app.compositor);
        q.xs               = xdg_wm_base_get_xdg_surface(app.wm_base, q.surf);
        xdg_surface_add_listener(q.xs, &pop_xs_listener, &q);
        q.popup = xdg_surface_get_popup(q.xs, x3, pq);
        xdg_popup_add_listener(q.popup, &pop_listener, &q);
        wl_surface_commit(q.surf);
        t0 = now_ms();
        CHECK(viewer_wait([&] { return q.configures > 0; }), "step 8g: no fallback configure");
        long waited = now_ms() - t0;
        CHECK(waited >= 150 && q.x == 20 && q.y == 50,
              "step 8g: fallback after %ld ms at %d,%d, want ~250 ms at 20,50", waited, q.x, q.y);
        {
            uint32_t qid = place_reqs.empty() ? 0 : place_reqs.back().surface_id;
            CHECK(viewer_wait([&] {
                      for (uint32_t ab : abandons)
                          if (ab == qid) return true;
                      return false;
                  }),
                  "step 8g: no POPUP_ABANDON after the timeout");
        }

        place_mode = PlaceMode::decline;
        for (Popup *x : {&q, &p}) {
            xdg_popup_destroy(x->popup);
            xdg_surface_destroy(x->xs);
            wl_surface_destroy(x->surf);
        }
        for (auto *x : {pp, pp2, pp3, pq}) xdg_positioner_destroy(x);
        wl_pointer_destroy(ptr); // seat v1: no release request
        xdg_toplevel_destroy(t3);
        xdg_surface_destroy(x3);
        wl_surface_destroy(s3);
        wl_buffer_destroy(b3);
        if (v2 >= 0) close(v2);
        wl_display_roundtrip(app.dpy);
    }

    // ---- 7. protocol errors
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
        "popup that is its own parent",
        [&](Conn &c) {
            wl_surface     *ps  = wl_compositor_create_surface(c.compositor);
            xdg_surface    *pxs = xdg_wm_base_get_xdg_surface(c.wm_base, ps);
            xdg_positioner *p   = xdg_wm_base_create_positioner(c.wm_base);
            xdg_positioner_set_size(p, 50, 50);
            xdg_positioner_set_anchor_rect(p, 0, 0, 1, 1);
            xdg_surface_get_popup(pxs, pxs, p);
        },
        &xdg_wm_base_interface, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT);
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
