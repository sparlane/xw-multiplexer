/*
 * test_decoration: zxdg_decoration_manager_v1.  Apps are told server_side
 * only when the primary viewer's real compositor can draw decorations
 * (VIEWER_FEATURES), and viewers learn each window's mode
 * (SURFACE_DECORATION) to ask their real compositor for the same.
 *
 *  1. With no viewer, a decoration gets configure(client_side) when it is
 *     made (before any buffer) and after set_mode(server_side), each
 *     followed by an xdg_surface.configure.
 *  2. A primary viewer at 22 reporting XWM_VIEWER_FEATURE_SSD: the app is
 *     reconfigured server_side (and its xdg_surface), and the viewer gets
 *     SURFACE_DECORATION(server) for the mapped window; a window mapped
 *     afterwards gets it right after its SURFACE_NEW.
 *  3. set_mode(client_side) is honoured (SURFACE_DECORATION(client));
 *     unset_mode goes back to server_side.
 *  4. A late viewer gets the current mode after SURFACE_NEW; a viewer at 21
 *     gets none.
 *  5. The primary viewer reporting no SSD (its real compositor refused):
 *     apps are reconfigured client_side.  A primary at 21 (which can't
 *     report it) means client_side too.
 *  6. Destroying the decoration object tells viewers nothing new and keeps
 *     the app working; destroying the toplevel first leaves it inert.
 *  7. A second decoration for a toplevel is already_constructed; an
 *     invalid mode is invalid_mode.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_decoration <viewer-socket-path>
 */
#define TEST_NAME "test_decoration"
#include "harness.hpp"
#include "../xdg-decoration-unstable-v1-client.h"

static zxdg_decoration_manager_v1 *mgr = nullptr;
static void reg_global(void *, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name))
        mgr = (zxdg_decoration_manager_v1 *)wl_registry_bind(
            r, name, &zxdg_decoration_manager_v1_interface, 1);
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static bool bind_mgr(App *a)
{
    mgr              = nullptr;
    wl_registry *reg = wl_display_get_registry(a->dpy);
    wl_registry_add_listener(reg, &reg_listener, nullptr);
    wl_display_roundtrip(a->dpy);
    return mgr != nullptr;
}

// A toplevel with a decoration: the modes it was configured with, and how
// many xdg_surface.configures it got.
struct Deco {
    Toplevel                     t;
    zxdg_toplevel_decoration_v1 *deco = nullptr;
    std::vector<uint32_t>        modes;
    int                          xs_configures = 0;
};
static void deco_configure(void *data, zxdg_toplevel_decoration_v1 *, uint32_t mode)
{
    ((Deco *)data)->modes.push_back(mode);
}
static const zxdg_toplevel_decoration_v1_listener deco_listener = {deco_configure};
static void xs_configure(void *data, xdg_surface *xs, uint32_t serial)
{
    auto *d                = (Deco *)data;
    d->t.configured_serial = serial;
    d->xs_configures++;
    xdg_surface_ack_configure(xs, serial);
}
static const xdg_surface_listener xs_listener = {xs_configure};

// A toplevel and its decoration (no buffer yet).
static void make(App *a, Deco *d)
{
    d->t.surf = wl_compositor_create_surface(a->comp);
    d->t.xs   = xdg_wm_base_get_xdg_surface(a->wm, d->t.surf);
    d->t.tl   = xdg_surface_get_toplevel(d->t.xs);
    xdg_surface_add_listener(d->t.xs, &xs_listener, d);
    d->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(mgr, d->t.tl);
    zxdg_toplevel_decoration_v1_add_listener(d->deco, &deco_listener, d);
    xdg_toplevel_set_title(d->t.tl, "decorated");
    wl_surface_commit(d->t.surf);
    wl_display_roundtrip(a->dpy);
}

static void draw(App *a, Toplevel *t)
{
    wl_surface_attach(t->surf, make_buffer(a, 32, 32, 0xff336699), 0, 0);
    wl_surface_damage(t->surf, 0, 0, 32, 32);
    wl_surface_commit(t->surf);
    wl_display_flush(a->dpy);
}

static uint32_t last(const Deco &d) { return d.modes.empty() ? 0 : d.modes.back(); }

// Run the app and drain v for ms milliseconds; the last SURFACE_DECORATION
// for `id` (0: none) goes to *mode.
static void pump(App *a, Viewer *v, int ms, uint32_t id = 0, uint32_t *mode = nullptr)
{
    const long end = now_ms() + ms;
    while (now_ms() < end) {
        if (!v) {
            wl_display_roundtrip(a->dpy);
            usleep(10000);
            continue;
        }
        Msg m;
        if (viewer_next(v, a, &m, 20) && m.type == XWM_MSG_SURFACE_DECORATION && mode &&
            payload<xwm_surface_decoration>(m).surface_id == id)
            *mode = payload<xwm_surface_decoration>(m).mode;
    }
}

static uint32_t wait_new(Viewer *v, App *a, uint32_t *deco_mode = nullptr)
{
    uint32_t id = 0;
    viewer_wait(
        v, a,
        [&](const Msg &m) {
            if (m.type == XWM_MSG_SURFACE_NEW &&
                payload<xwm_surface_new>(m).role == XWM_SURFACE_ROLE_TOPLEVEL)
                id = payload<xwm_surface_new>(m).surface_id;
            if (id && m.type == XWM_MSG_SURFACE_DECORATION &&
                payload<xwm_surface_decoration>(m).surface_id == id && deco_mode)
                *deco_mode = payload<xwm_surface_decoration>(m).mode;
            // Up to its first FRAME (SURFACE_DECORATION comes before it)
            return id && m.type == XWM_MSG_FRAME && payload<xwm_frame>(m).surface_id == id;
        },
        2000);
    return id;
}

static void features(Viewer *v, uint32_t flags)
{
    xwm_viewer_features f{flags};
    viewer_send(v, XWM_MSG_VIEWER_FEATURES, &f, sizeof(f));
}

static const uint32_t CSD = ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
static const uint32_t SSD = ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    App a;
    if (!app_open(&a) || !bind_mgr(&a)) {
        fprintf(stderr, TEST_NAME ": FAIL: can't connect the app or no decoration manager\n");
        return 1;
    }

    // 1. No viewer: client side
    Deco d;
    make(&a, &d);
    CHECK(d.modes.size() == 1 && last(d) == CSD, "1: configure at creation: %zu, mode %u",
          d.modes.size(), last(d));
    int xs = d.xs_configures;
    zxdg_toplevel_decoration_v1_set_mode(d.deco, SSD);
    wl_display_roundtrip(a.dpy);
    CHECK(d.modes.size() == 2 && last(d) == CSD && d.xs_configures == xs + 1,
          "1: set_mode(server) without a viewer: mode %u, xdg_surface.configure %d", last(d),
          d.xs_configures - xs);
    draw(&a, &d.t);

    // 2. A viewer that can do server side
    Viewer v;
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");
    uint32_t       mode = 0;
    const uint32_t id   = wait_new(&v, &a, &mode);
    CHECK(id != 0 && mode == XWM_DECORATION_CLIENT_SIDE,
          "2: SURFACE_DECORATION(client) after SURFACE_NEW (got %u)", mode);
    xs = d.xs_configures;
    features(&v, XWM_VIEWER_FEATURE_SSD);
    pump(&a, &v, 150, id, &mode);
    CHECK(last(d) == SSD && d.xs_configures == xs + 1 && mode == XWM_DECORATION_SERVER_SIDE,
          "2: after SSD: app mode %u (xdg_surface.configure %d), viewer mode %u", last(d),
          d.xs_configures - xs, mode);
    Deco d2;
    make(&a, &d2);
    CHECK(last(d2) == SSD, "2: a new decoration's mode %u", last(d2));
    draw(&a, &d2.t);
    uint32_t       mode2 = 0;
    const uint32_t id2   = wait_new(&v, &a, &mode2);
    CHECK(id2 && mode2 == XWM_DECORATION_SERVER_SIDE,
          "2: a new window: SURFACE_DECORATION %u before its frame", mode2);

    // 3. The app's choice
    zxdg_toplevel_decoration_v1_set_mode(d.deco, CSD);
    pump(&a, &v, 100, id, &mode);
    CHECK(last(d) == CSD && mode == XWM_DECORATION_CLIENT_SIDE,
          "3: set_mode(client): app %u, viewer %u", last(d), mode);
    zxdg_toplevel_decoration_v1_unset_mode(d.deco);
    pump(&a, &v, 100, id, &mode);
    CHECK(last(d) == SSD && mode == XWM_DECORATION_SERVER_SIDE, "3: unset_mode: app %u, viewer %u",
          last(d), mode);

    // 4. Late viewers
    {
        Viewer late, old;
        CHECK(viewer_connect(&late, argv[1]), "4: late viewer");
        CHECK(viewer_connect(&old, argv[1], 21), "4: viewer at 21");
        uint32_t lm = 0;
        viewer_wait(
            &late, &a,
            [&](const Msg &m) {
                if (m.type == XWM_MSG_SURFACE_DECORATION &&
                    payload<xwm_surface_decoration>(m).surface_id == id)
                    lm = payload<xwm_surface_decoration>(m).mode;
                return m.type == XWM_MSG_FRAME && payload<xwm_frame>(m).surface_id == id;
            },
            2000);
        CHECK(lm == XWM_DECORATION_SERVER_SIDE, "4: late viewer's mode %u", lm);
        bool got = false;
        viewer_wait(
            &old, &a,
            [&](const Msg &m) {
                got |= m.type == XWM_MSG_SURFACE_DECORATION;
                return m.type == XWM_MSG_FRAME && payload<xwm_frame>(m).surface_id == id2;
            },
            2000);
        CHECK(!got, "4: a viewer at 21 got SURFACE_DECORATION");
        viewer_close(&late);
        viewer_close(&old);
    }

    // 5. No longer available
    features(&v, 0);
    pump(&a, &v, 150, id, &mode);
    CHECK(last(d) == CSD && last(d2) == CSD && mode == XWM_DECORATION_CLIENT_SIDE,
          "5: refused: apps %u %u, viewer %u", last(d), last(d2), mode);
    features(&v, XWM_VIEWER_FEATURE_SSD);
    pump(&a, &v, 150, id, &mode);
    CHECK(last(d) == SSD, "5: available again: %u", last(d));
    viewer_close(&v);
    {
        Viewer old;
        CHECK(viewer_connect(&old, argv[1], 21), "5: viewer at 21");
        features(&old, XWM_VIEWER_FEATURE_SSD); // not in its version: ignored
        pump(&a, &old, 150);
        CHECK(last(d) == CSD && last(d2) == CSD, "5: primary at 21: apps %u %u", last(d), last(d2));
        viewer_close(&old);
    }

    // 6. Destroying the decoration, then the toplevel before its decoration
    zxdg_toplevel_decoration_v1_destroy(d.deco);
    draw(&a, &d.t);
    xdg_toplevel_destroy(d2.t.tl);
    zxdg_toplevel_decoration_v1_set_mode(d2.deco, SSD); // inert
    wl_display_roundtrip(a.dpy);
    CHECK(wl_display_get_error(a.dpy) == 0, "6: the app got an error");
    zxdg_toplevel_decoration_v1_destroy(d2.deco);

    // 7. Errors, each on its own connection
    {
        App e;
        CHECK(app_open(&e) && bind_mgr(&e), "7: app");
        Deco ed;
        make(&e, &ed);
        zxdg_decoration_manager_v1_get_toplevel_decoration(mgr, ed.t.tl);
        CHECK(app_protocol_error(&e, &zxdg_decoration_manager_v1_interface,
                                 ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED),
              "7: a second decoration isn't already_constructed");
        app_close(&e);
    }
    {
        App e;
        CHECK(app_open(&e) && bind_mgr(&e), "7: app");
        Deco ed;
        make(&e, &ed);
        zxdg_toplevel_decoration_v1_set_mode(ed.deco, 7);
        CHECK(app_protocol_error(&e, &zxdg_toplevel_decoration_v1_interface,
                                 ZXDG_TOPLEVEL_DECORATION_V1_ERROR_INVALID_MODE),
              "7: mode 7 isn't invalid_mode");
        app_close(&e);
    }

    app_close(&a);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
