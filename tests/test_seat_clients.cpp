/*
 * test_seat_clients: keyboard and pointer events reach the right client.
 *
 * Two Wayland apps in this process, A and B (B binds two wl_keyboards), and
 * one viewer, which learns each app's surface id from its app_id.
 *
 *  1. Creating B's toplevel moves keyboard focus from A to B: A gets leave,
 *     both of B's keyboards get enter followed by modifiers.
 *  2. Keys for B's surface reach both of B's keyboards and none of A's.
 *  3. A key for A's surface moves focus: B gets leave, A gets enter with the
 *     current modifiers (Shift, sent earlier), then the key.
 *  4. A key with surface_id 0 goes to the current focus (A).
 *  5. Pointer: enter/motion/button on B reach only B's pointer; entering A's
 *     surface sends B leave and A enter; motion then reaches only A.
 *  6. A keyboard A binds while focused gets keymap and enter.
 *  7. A destroys its focused surface: focus is dropped (no crash, no events
 *     for the dead surface); a key for B then focuses B.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_seat_clients <viewer-socket-path>
 */
#include "../common/wire.hpp"
#include "../xdg-shell-client.h"
#include <wayland-client.h>
#include <linux/input-event-codes.h>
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
            fprintf(stderr, "test_seat_clients: FAIL line %d: ", __LINE__);                        \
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

// One event as seen by an app's keyboard or pointer.
struct Ev {
    std::string what;  // "enter", "leave", "key", "mods", "keymap", "motion", "button"
    uint32_t    a = 0; // key / button / depressed mods
};

struct Kbd {
    wl_keyboard    *kbd = nullptr;
    std::vector<Ev> evs;
    int             count(const char *what) const
    {
        int n = 0;
        for (auto &e : evs) n += e.what == what;
        return n;
    }
};

struct App {
    const char        *name;
    wl_display        *dpy        = nullptr;
    wl_compositor     *compositor = nullptr;
    wl_shm            *shm        = nullptr;
    xdg_wm_base       *wm_base    = nullptr;
    wl_seat           *seat       = nullptr;
    wl_surface        *surf       = nullptr;
    xdg_surface       *xs         = nullptr;
    xdg_toplevel      *tl         = nullptr;
    wl_buffer         *buf        = nullptr;
    wl_pointer        *ptr        = nullptr;
    std::vector<Kbd *> kbds;
    std::vector<Ev>    ptr_evs;
    bool               configured = false;
    uint32_t           surface_id = 0; // as the viewer knows it
    int                ptr_count(const char *what) const
    {
        int n = 0;
        for (auto &e : ptr_evs) n += e.what == what;
        return n;
    }
    void clear()
    {
        for (auto *k : kbds) k->evs.clear();
        ptr_evs.clear();
    }
};

// ---- listeners (data = Kbd* / App*)
static void kb_keymap(void *d, wl_keyboard *, uint32_t, int32_t fd, uint32_t)
{
    close(fd);
    ((Kbd *)d)->evs.push_back({"keymap"});
}
static void kb_enter(void *d, wl_keyboard *, uint32_t, wl_surface *, wl_array *)
{
    ((Kbd *)d)->evs.push_back({"enter"});
}
static void kb_leave(void *d, wl_keyboard *, uint32_t, wl_surface *)
{
    ((Kbd *)d)->evs.push_back({"leave"});
}
static void kb_key(void *d, wl_keyboard *, uint32_t, uint32_t, uint32_t key, uint32_t)
{
    ((Kbd *)d)->evs.push_back({"key", key});
}
static void kb_mods(void *d, wl_keyboard *, uint32_t, uint32_t dep, uint32_t, uint32_t, uint32_t)
{
    ((Kbd *)d)->evs.push_back({"mods", dep});
}
static void                       kb_repeat(void *, wl_keyboard *, int32_t, int32_t) {}
static const wl_keyboard_listener kb_listener = {kb_keymap, kb_enter, kb_leave,
                                                 kb_key,    kb_mods,  kb_repeat};

static void p_enter(void *d, wl_pointer *, uint32_t, wl_surface *, wl_fixed_t, wl_fixed_t)
{
    ((App *)d)->ptr_evs.push_back({"enter"});
}
static void p_leave(void *d, wl_pointer *, uint32_t, wl_surface *)
{
    ((App *)d)->ptr_evs.push_back({"leave"});
}
static void p_motion(void *d, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t)
{
    ((App *)d)->ptr_evs.push_back({"motion"});
}
static void p_button(void *d, wl_pointer *, uint32_t, uint32_t, uint32_t b, uint32_t)
{
    ((App *)d)->ptr_evs.push_back({"button", b});
}
static void                      p_axis(void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {}
static void                      p_frame(void *, wl_pointer *) {}
static void                      p_axis_source(void *, wl_pointer *, uint32_t) {}
static void                      p_axis_stop(void *, wl_pointer *, uint32_t, uint32_t) {}
static void                      p_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) {}
static const wl_pointer_listener p_listener = {p_enter,       p_leave,     p_motion,
                                               p_button,      p_axis,      p_frame,
                                               p_axis_source, p_axis_stop, p_axis_discrete};

static void ping(void *, xdg_wm_base *b, uint32_t s) { xdg_wm_base_pong(b, s); }
static const xdg_wm_base_listener wm_listener = {ping};
static void                       xs_configure(void *d, xdg_surface *s, uint32_t serial)
{
    ((App *)d)->configured = true;
    xdg_surface_ack_configure(s, serial);
}
static const xdg_surface_listener xs_listener = {xs_configure};
static void tl_configure(void *, xdg_toplevel *, int32_t, int32_t, wl_array *) {}
static void tl_close(void *, xdg_toplevel *) {}
static const xdg_toplevel_listener tl_listener = {tl_configure, tl_close, nullptr, nullptr};

static void reg_global(void *d, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    auto *app = (App *)d;
    if (!strcmp(iface, wl_compositor_interface.name))
        app->compositor = (wl_compositor *)wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        app->shm = (wl_shm *)wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        app->wm_base = (xdg_wm_base *)wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(app->wm_base, &wm_listener, nullptr);
    } else if (!strcmp(iface, wl_seat_interface.name))
        app->seat = (wl_seat *)wl_registry_bind(r, name, &wl_seat_interface, 5);
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static std::vector<App *> apps;

// Dispatch every app until pred() holds or timeout_ms passes.
static bool wait_for(const std::function<bool()> &pred, int timeout_ms = 2000)
{
    long until = now_ms() + timeout_ms;
    for (;;) {
        for (auto *app : apps) {
            if (!app->dpy) continue;
            wl_display_flush(app->dpy);
            pollfd p{wl_display_get_fd(app->dpy), POLLIN, 0};
            if (poll(&p, 1, 5) > 0)
                wl_display_dispatch(app->dpy);
            else
                wl_display_dispatch_pending(app->dpy);
        }
        if (pred()) return true;
        if (now_ms() >= until) return false;
    }
}
static void settle(int ms = 200)
{
    wait_for([] { return false; }, ms);
}

static Kbd *add_keyboard(App &app)
{
    auto *k = new Kbd{};
    k->kbd  = wl_seat_get_keyboard(app.seat);
    wl_keyboard_add_listener(k->kbd, &kb_listener, k);
    app.kbds.push_back(k);
    return k;
}

static bool app_start(App &app, int keyboards)
{
    app.dpy = wl_display_connect(nullptr);
    if (!app.dpy) return false;
    wl_registry *reg = wl_display_get_registry(app.dpy);
    wl_registry_add_listener(reg, &reg_listener, &app);
    wl_display_roundtrip(app.dpy);
    if (!app.compositor || !app.shm || !app.wm_base || !app.seat) return false;
    for (int i = 0; i < keyboards; ++i) add_keyboard(app);
    app.ptr = wl_seat_get_pointer(app.seat);
    wl_pointer_add_listener(app.ptr, &p_listener, &app);
    wl_display_roundtrip(app.dpy);
    return true;
}

static void app_map(App &app)
{
    app.surf = wl_compositor_create_surface(app.compositor);
    app.xs   = xdg_wm_base_get_xdg_surface(app.wm_base, app.surf);
    xdg_surface_add_listener(app.xs, &xs_listener, &app);
    app.tl = xdg_surface_get_toplevel(app.xs);
    xdg_toplevel_add_listener(app.tl, &tl_listener, nullptr);
    xdg_toplevel_set_app_id(app.tl, app.name);
    wl_surface_commit(app.surf);
    wait_for([&] { return app.configured; });

    const int W = 32, H = 32;
    size_t    size = (size_t)W * H * 4;
    int       fd   = memfd_create("test-seat-clients", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)size) < 0) return;
    wl_shm_pool *pool = wl_shm_create_pool(app.shm, fd, (int32_t)size);
    app.buf           = wl_shm_pool_create_buffer(pool, 0, W, H, W * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_surface_attach(app.surf, app.buf, 0, 0);
    wl_surface_damage_buffer(app.surf, 0, 0, W, H);
    wl_surface_commit(app.surf);
    wl_display_roundtrip(app.dpy);
}

// ---- viewer
static int                             vfd = -1;
static std::vector<uint8_t>            vin;
static std::map<std::string, uint32_t> id_by_app;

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
        if (h.msg_type == XWM_MSG_SURFACE_APP_ID &&
            h.payload_length >= sizeof(xwm_surface_app_id)) {
            xwm_surface_app_id sa;
            memcpy(&sa, vin.data() + off + sizeof(h), sizeof(sa));
            sa.app_id[sizeof(sa.app_id) - 1] = '\0';
            id_by_app[sa.app_id]             = sa.surface_id;
        }
        off += sizeof(h) + h.payload_length;
    }
    vin.erase(vin.begin(), vin.begin() + (ptrdiff_t)off);
}

static void key(uint32_t surface_id, uint32_t code, uint32_t state)
{
    xwm_input_key k{};
    k.surface_id = surface_id;
    k.key        = code;
    k.state      = state;
    xwm_send(vfd, XWM_MSG_INPUT_KEY, &k, sizeof(k));
}
static void mods(uint32_t depressed)
{
    xwm_input_key k{};
    k.key            = XWM_KEY_MODIFIERS_ONLY;
    k.mods_depressed = depressed;
    xwm_send(vfd, XWM_MSG_INPUT_KEY, &k, sizeof(k));
}
static void ptr(uint32_t surface_id, uint32_t type, uint32_t button = 0)
{
    xwm_input_ptr p{};
    p.surface_id   = surface_id;
    p.event_type   = type;
    p.x            = wl_fixed_from_int(5);
    p.y            = wl_fixed_from_int(5);
    p.button       = button;
    p.button_state = WL_POINTER_BUTTON_STATE_PRESSED;
    xwm_send(vfd, XWM_MSG_INPUT_PTR, &p, sizeof(p));
}

static int total(const App &app, const char *what)
{
    int n = 0;
    for (auto *k : app.kbds) n += k->count(what);
    return n;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: test_seat_clients <viewer-sock>\n");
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

    App a, b;
    a.name = "seat-test-A";
    b.name = "seat-test-B";
    apps   = {&a, &b};
    if (!app_start(a, 1) || !app_start(b, 2)) {
        fprintf(stderr, "test_seat_clients: app setup failed\n");
        return 1;
    }

    // ---- 1. creating toplevels moves keyboard focus to the newest
    app_map(a);
    CHECK(wait_for([&] { return total(a, "enter") == 1; }), "step 1: A not focused on map");
    a.clear();
    app_map(b);
    CHECK(wait_for([&] { return b.kbds[0]->count("enter") && b.kbds[1]->count("enter"); }),
          "step 1: B's keyboards did not both get enter");
    settle();
    CHECK(total(a, "leave") == 1, "step 1: A got %d leave", total(a, "leave"));
    for (auto *k : b.kbds) {
        bool mods_after_enter = false;
        for (size_t i = 0; i + 1 < k->evs.size(); ++i)
            mods_after_enter |= k->evs[i].what == "enter" && k->evs[i + 1].what == "mods";
        CHECK(mods_after_enter, "step 1: enter not followed by modifiers");
    }

    long until = now_ms() + 2000;
    while (now_ms() < until && id_by_app.size() < 2) {
        usleep(20 * 1000);
        viewer_pump();
    }
    a.surface_id = id_by_app[a.name];
    b.surface_id = id_by_app[b.name];
    if (!a.surface_id || !b.surface_id) {
        fprintf(stderr, "test_seat_clients: viewer never learned the surface ids\n");
        return 1;
    }

    // ---- 2. keys for B reach both of B's keyboards, none of A's
    a.clear(), b.clear();
    key(b.surface_id, KEY_B, 1);
    key(b.surface_id, KEY_B, 0);
    CHECK(wait_for([&] { return b.kbds[0]->count("key") == 2 && b.kbds[1]->count("key") == 2; }),
          "step 2: B's keyboards got %d/%d keys", b.kbds[0]->count("key"), b.kbds[1]->count("key"));
    settle(100);
    CHECK(total(a, "key") == 0, "step 2: A got %d of B's keys", total(a, "key"));

    // ---- 3. key for A moves focus, enter carries current modifiers
    mods(1); // Shift
    settle(100);
    a.clear(), b.clear();
    key(a.surface_id, KEY_A, 1);
    CHECK(wait_for([&] { return total(a, "key") == 1; }), "step 3: A did not get its key");
    settle(100);
    CHECK(total(b, "leave") == 2, "step 3: B's keyboards got %d leave (want 2)", total(b, "leave"));
    CHECK(total(b, "key") == 0, "step 3: B got A's key");
    {
        auto &e = a.kbds[0]->evs;
        CHECK(e.size() >= 3 && e[0].what == "enter" && e[1].what == "mods" && e[1].a == 1 &&
                  e[2].what == "key" && e[2].a == KEY_A,
              "step 3: A's events not enter, mods(Shift), key");
    }

    // ---- 4. surface_id 0: current focus
    a.clear(), b.clear();
    key(0, KEY_C, 1);
    CHECK(wait_for([&] { return total(a, "key") == 1; }), "step 4: focus-less key not sent to A");
    settle(100);
    CHECK(total(b, "key") == 0, "step 4: B got the key");

    // ---- 5. pointer goes to the entered client only
    a.clear(), b.clear();
    ptr(b.surface_id, XWM_PTR_ENTER);
    ptr(b.surface_id, XWM_PTR_MOTION);
    ptr(b.surface_id, XWM_PTR_BUTTON, BTN_LEFT);
    CHECK(wait_for([&] { return b.ptr_count("button") == 1; }), "step 5: B's pointer not driven");
    settle(100);
    CHECK(b.ptr_count("enter") == 1 && b.ptr_count("motion") == 1, "step 5: B enter/motion %d/%d",
          b.ptr_count("enter"), b.ptr_count("motion"));
    CHECK(a.ptr_evs.empty(), "step 5: A's pointer got %zu events", a.ptr_evs.size());
    a.clear(), b.clear();
    ptr(a.surface_id, XWM_PTR_ENTER);
    ptr(a.surface_id, XWM_PTR_MOTION);
    CHECK(wait_for([&] { return a.ptr_count("motion") == 1; }), "step 5: A's pointer not driven");
    settle(100);
    CHECK(b.ptr_count("leave") == 1 && b.ptr_count("motion") == 0,
          "step 5: B leave/motion %d/%d after enter on A", b.ptr_count("leave"),
          b.ptr_count("motion"));
    CHECK(a.ptr_count("enter") == 1, "step 5: A got %d pointer enters", a.ptr_count("enter"));

    // ---- 6. keyboard bound while focused gets keymap + enter
    Kbd *late = add_keyboard(a);
    CHECK(wait_for([&] { return late->count("enter") == 1; }) && late->count("keymap") == 1,
          "step 6: late keyboard got keymap %d enter %d", late->count("keymap"),
          late->count("enter"));

    // ---- 7. focused surface destroyed
    xdg_toplevel_destroy(a.tl);
    xdg_surface_destroy(a.xs);
    wl_surface_destroy(a.surf);
    wl_display_roundtrip(a.dpy);
    a.clear(), b.clear();
    key(0, KEY_D, 1); // no focus any more: delivered nowhere
    ptr(0, XWM_PTR_MOTION);
    settle(150);
    CHECK(total(a, "key") == 0 && total(b, "key") == 0, "step 7: focus-less key delivered");
    key(b.surface_id, KEY_E, 1);
    CHECK(wait_for([&] { return total(b, "key") == 2; }), "step 7: B not refocused (%d keys)",
          total(b, "key"));
    CHECK(total(b, "enter") == 2 && total(a, "leave") == 0,
          "step 7: B enter %d, A leave %d (destroyed surface must not get leave)",
          total(b, "enter"), total(a, "leave"));

    for (App *app : apps) {
        for (auto *k : app->kbds) {
            wl_keyboard_release(k->kbd);
            delete k;
        }
        wl_pointer_release(app->ptr);
        wl_display_roundtrip(app->dpy);
        wl_display_disconnect(app->dpy);
    }
    close(vfd);

    if (failures) {
        fprintf(stderr, "test_seat_clients: FAIL (%d checks)\n", failures);
        return 1;
    }
    printf("test_seat_clients: OK\n");
    return 0;
}
