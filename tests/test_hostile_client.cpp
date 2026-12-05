// Wayland clients that use the protocol in unusual (but legal, or at least
// survivable) ways.  Each case runs on its own connection; afterwards a fresh
// connection must still get a roundtrip, so a case that crashes the server
// fails here.  Memory errors that don't crash are caught when this runs
// against xw-server-asan (make asan-check).
//
// usage: WAYLAND_DISPLAY=<session> test_hostile_client
#include <wayland-client.h>

#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <functional>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "test_hostile_client: FAIL: " __VA_ARGS__);                            \
            fprintf(stderr, "\n");                                                                 \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

struct conn {
    wl_display       *dpy  = nullptr;
    wl_registry      *reg  = nullptr;
    wl_compositor    *comp = nullptr;
    wl_subcompositor *sub  = nullptr;
};

static void reg_global(void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    auto *c = (conn *)data;
    if (!strcmp(iface, wl_compositor_interface.name))
        c->comp = (wl_compositor *)wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_subcompositor_interface.name))
        c->sub = (wl_subcompositor *)wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static bool conn_open(conn *c)
{
    c->dpy = wl_display_connect(nullptr);
    if (!c->dpy) return false;
    c->reg = wl_display_get_registry(c->dpy);
    wl_registry_add_listener(c->reg, &reg_listener, c);
    return wl_display_roundtrip(c->dpy) >= 0 && c->comp && c->sub;
}

static void conn_close(conn *c)
{
    if (c->dpy) wl_display_disconnect(c->dpy);
    *c = conn{};
}

static long now_ms()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

// Dispatch events until done() or timeout_ms passes.  Returns done().
static bool dispatch_until(conn *c, const std::function<bool()> &done, int timeout_ms)
{
    long end = now_ms() + timeout_ms;
    while (!done()) {
        long left = end - now_ms();
        if (left <= 0) break;
        if (wl_display_dispatch_pending(c->dpy) < 0) return false;
        if (wl_display_flush(c->dpy) < 0) return false;
        pollfd pfd{wl_display_get_fd(c->dpy), POLLIN, 0};
        if (poll(&pfd, 1, (int)left) > 0 && wl_display_dispatch(c->dpy) < 0) return false;
    }
    return done();
}

// The server is still alive and answering a new client.
static bool server_alive()
{
    conn c;
    bool ok = conn_open(&c) && wl_display_roundtrip(c.dpy) >= 0;
    conn_close(&c);
    return ok;
}

// Several frame callbacks must all fire, whether requested before one
// commit or across commits that come faster than the compositor's tick.
static void cb_done(void *data, wl_callback *cb, uint32_t)
{
    ++*(int *)data;
    wl_callback_destroy(cb);
}
static const wl_callback_listener cb_listener = {cb_done};

static void case_frame_callbacks()
{
    conn c;
    CHECK(conn_open(&c), "connect");
    wl_surface *s     = wl_compositor_create_surface(c.comp);
    int         fired = 0;
    for (int i = 0; i < 2; ++i) wl_callback_add_listener(wl_surface_frame(s), &cb_listener, &fired);
    wl_surface_commit(s);
    CHECK(dispatch_until(
              &c, [&] { return fired == 2; }, 2000),
          "two frame callbacks before one commit: %d of 2 fired", fired);

    // Two commits in a row, each with a callback (faster than the tick).
    fired = 0;
    wl_callback_add_listener(wl_surface_frame(s), &cb_listener, &fired);
    wl_surface_commit(s);
    wl_callback_add_listener(wl_surface_frame(s), &cb_listener, &fired);
    wl_surface_commit(s);
    CHECK(dispatch_until(
              &c, [&] { return fired == 2; }, 2000),
          "frame callbacks on two quick commits: %d of 2 fired", fired);

    // Callbacks requested but never committed die with the surface.
    wl_surface_frame(s);
    wl_surface_destroy(s);
    CHECK(wl_display_roundtrip(c.dpy) >= 0, "destroy surface with an uncommitted callback");
    conn_close(&c);

    // A client that disconnects with callbacks pending, on a surface whose
    // id is higher than the callbacks' (ids are reused: the callbacks may
    // be destroyed before the surface on teardown).
    CHECK(conn_open(&c), "connect");
    wl_surface *a = wl_compositor_create_surface(c.comp);
    wl_surface *b = wl_compositor_create_surface(c.comp);
    wl_surface_destroy(a); // frees a low id for the callback
    wl_display_roundtrip(c.dpy);
    wl_surface_frame(b); // reuses a's id: lower than b's
    wl_surface_commit(b);
    wl_surface_frame(b);
    wl_display_flush(c.dpy);
    conn_close(&c);
    CHECK(server_alive(), "server alive after disconnect with pending callbacks");
}

// A wl_subsurface whose wl_surface (or parent) is gone becomes inert:
// requests on it must not touch the destroyed surface.
static void case_subsurface_orphaned()
{
    conn c;
    CHECK(conn_open(&c), "connect");
    wl_surface    *parent = wl_compositor_create_surface(c.comp);
    wl_surface    *child  = wl_compositor_create_surface(c.comp);
    wl_subsurface *ss     = wl_subcompositor_get_subsurface(c.sub, child, parent);
    wl_surface_destroy(child);
    wl_display_roundtrip(c.dpy);
    // Reuse the freed memory with new surfaces, then poke the subsurface.
    for (int i = 0; i < 32; ++i) wl_compositor_create_surface(c.comp);
    wl_display_roundtrip(c.dpy);
    wl_subsurface_set_position(ss, 123, 456);
    wl_subsurface_place_above(ss, parent);
    wl_subsurface_set_sync(ss);
    wl_subsurface_set_desync(ss);
    wl_surface_commit(parent);
    CHECK(wl_display_roundtrip(c.dpy) >= 0, "requests on a subsurface whose surface is gone");
    wl_subsurface_destroy(ss);
    CHECK(wl_display_roundtrip(c.dpy) >= 0, "destroying it");

    // Parent destroyed first.
    parent = wl_compositor_create_surface(c.comp);
    child  = wl_compositor_create_surface(c.comp);
    ss     = wl_subcompositor_get_subsurface(c.sub, child, parent);
    wl_surface_destroy(parent);
    wl_display_roundtrip(c.dpy);
    wl_subsurface_set_position(ss, 1, 2);
    wl_surface_commit(child);
    CHECK(wl_display_roundtrip(c.dpy) >= 0, "requests on a subsurface whose parent is gone");
    wl_subsurface_destroy(ss);
    wl_surface_destroy(child);
    CHECK(wl_display_roundtrip(c.dpy) >= 0, "destroying them");

    // Disconnecting with a live subsurface tree tears it down in id order.
    parent = wl_compositor_create_surface(c.comp);
    child  = wl_compositor_create_surface(c.comp);
    wl_subcompositor_get_subsurface(c.sub, child, parent);
    wl_display_flush(c.dpy);
    conn_close(&c);
    CHECK(server_alive(), "server alive after subsurface cases");
}

int main()
{
    struct {
        const char *name;
        void (*fn)();
    } cases[] = {
        {"frame_callbacks", case_frame_callbacks},
        {"subsurface_orphaned", case_subsurface_orphaned},
    };
    for (auto &cs : cases) {
        int before = failures;
        cs.fn();
        CHECK(server_alive(), "server alive after %s", cs.name);
        printf("test_hostile_client: %s %s\n", cs.name, failures == before ? "ok" : "FAILED");
    }
    if (failures) return 1;
    printf("test_hostile_client: OK\n");
    return 0;
}
