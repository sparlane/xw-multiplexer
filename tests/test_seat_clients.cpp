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
 *  8. enter reports keys already held (pressed on B, focus then moves to A).
 *  9. A key for a surface id that no longer exists is dropped.
 * 10. A modifiers-only update naming a surface moves keyboard focus there.
 * 11. Implicit grab: with a button held on B, entering A is deferred and
 *     motion over A is dropped; the release goes to B, then A gets enter.
 * 12. Motion naming a surface without focus retargets pointer focus to it.
 * 13. Re-entering the focused surface is a motion, not a second enter.
 * 14. A pointer bound by the pointer-focused client gets enter.
 * 16. The first viewer clicks to take primary back: its motion isn't
 *     forwarded, the press enters the surface first, and viewer 2's
 *     motion is then dropped.
 * 17. Serials: xdg_toplevel.move with a serial B wasn't sent, or after the
 *     button's release, is ignored; with the held press's serial it goes
 *     to the viewer.  wl_data_device.set_selection from A (no keyboard
 *     focus, bogus serial) is refused (cancelled); from B it is offered.
 * 15. A second viewer taking over (primary) releases keys held through the
 *     first viewer before its own key arrives. Late leave events cannot
 *     reclaim focus, but a shifted key press can.
 * 18. Primary disconnect releases held input with and without a successor.
 *  7. (last) A destroys its focused surface: focus is dropped (no crash, no
 *     events for the dead surface); a key for B then focuses B.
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
    std::string           what;  // "enter", "leave", "key", "mods", "keymap", "motion", "button"
    uint32_t              a = 0; // key / button / depressed mods
    uint32_t              b = 0; // key / button state
    std::vector<uint32_t> keys;  // enter: keys reported as held
    uint32_t              serial = 0;
    wl_fixed_t            x = 0, y = 0; // pointer enter, in surface coordinates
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
    const char             *name;
    wl_display             *dpy        = nullptr;
    wl_compositor          *compositor = nullptr;
    wl_shm                 *shm        = nullptr;
    xdg_wm_base            *wm_base    = nullptr;
    wl_seat                *seat       = nullptr;
    wl_data_device_manager *ddm        = nullptr;
    wl_surface             *surf       = nullptr;
    xdg_surface            *xs         = nullptr;
    xdg_toplevel           *tl         = nullptr;
    wl_buffer              *buf        = nullptr;
    wl_pointer             *ptr        = nullptr;
    std::vector<Kbd *>      kbds;
    std::vector<Ev>         ptr_evs;
    bool                    configured    = false;
    uint32_t                surface_id    = 0; // as the viewer knows it
    int                     tl_configures = 0;
    int32_t                 cfg_w = -1, cfg_h = -1;
    int                     ptr_count(const char *what) const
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
static void kb_enter(void *d, wl_keyboard *, uint32_t serial, wl_surface *, wl_array *held)
{
    Ev e{"enter"};
    e.serial = serial;
    for (uint32_t *k = (uint32_t *)held->data;
         (const char *)k < (const char *)held->data + held->size; ++k)
        e.keys.push_back(*k);
    ((Kbd *)d)->evs.push_back(e);
}
static void kb_leave(void *d, wl_keyboard *, uint32_t, wl_surface *)
{
    ((Kbd *)d)->evs.push_back({"leave"});
}
static void kb_key(void *d, wl_keyboard *, uint32_t, uint32_t, uint32_t key, uint32_t st)
{
    ((Kbd *)d)->evs.push_back({"key", key, st});
}
static void kb_mods(void *d, wl_keyboard *, uint32_t, uint32_t dep, uint32_t, uint32_t, uint32_t)
{
    ((Kbd *)d)->evs.push_back({"mods", dep});
}
static void                       kb_repeat(void *, wl_keyboard *, int32_t, int32_t) {}
static const wl_keyboard_listener kb_listener = {kb_keymap, kb_enter, kb_leave,
                                                 kb_key,    kb_mods,  kb_repeat};

static void p_enter(void *d, wl_pointer *, uint32_t, wl_surface *, wl_fixed_t x, wl_fixed_t y)
{
    Ev e{"enter"};
    e.x = x;
    e.y = y;
    ((App *)d)->ptr_evs.push_back(e);
}
static void p_leave(void *d, wl_pointer *, uint32_t, wl_surface *)
{
    ((App *)d)->ptr_evs.push_back({"leave"});
}
static void p_motion(void *d, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t)
{
    ((App *)d)->ptr_evs.push_back({"motion"});
}
static void p_button(void *d, wl_pointer *, uint32_t serial, uint32_t, uint32_t b, uint32_t st)
{
    Ev e{"button", b, st};
    e.serial = serial;
    ((App *)d)->ptr_evs.push_back(e);
}
static void p_axis(void *d, wl_pointer *, uint32_t, uint32_t, wl_fixed_t)
{
    ((App *)d)->ptr_evs.push_back({"axis"});
}
static void                      p_frame(void *, wl_pointer *) {}
static void                      p_axis_source(void *, wl_pointer *, uint32_t) {}
static void                      p_axis_stop(void *, wl_pointer *, uint32_t, uint32_t) {}
static void                      p_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) {}
static const wl_pointer_listener p_listener = {p_enter,       p_leave,     p_motion,
                                               p_button,      p_axis,      p_frame,
                                               p_axis_source, p_axis_stop, p_axis_discrete};

// wl_data_source: only cancelled matters
static int  ds_cancelled = 0;
static void ds_target(void *, wl_data_source *, const char *) {}
static void ds_send(void *, wl_data_source *, const char *, int32_t fd) { close(fd); }
static void ds_cancelled_cb(void *, wl_data_source *) { ds_cancelled++; }
static void ds_dnd_drop(void *, wl_data_source *) {}
static void ds_dnd_finished(void *, wl_data_source *) {}
static void ds_action(void *, wl_data_source *, uint32_t) {}
static const wl_data_source_listener ds_listener = {ds_target,   ds_send,         ds_cancelled_cb,
                                                    ds_dnd_drop, ds_dnd_finished, ds_action};

static void ping(void *, xdg_wm_base *b, uint32_t s) { xdg_wm_base_pong(b, s); }
static const xdg_wm_base_listener wm_listener = {ping};
static void                       xs_configure(void *d, xdg_surface *s, uint32_t serial)
{
    ((App *)d)->configured = true;
    xdg_surface_ack_configure(s, serial);
}
static const xdg_surface_listener xs_listener = {xs_configure};
static void tl_configure(void *d, xdg_toplevel *, int32_t w, int32_t h, wl_array *)
{
    auto *app = (App *)d;
    app->tl_configures++;
    app->cfg_w = w;
    app->cfg_h = h;
}
static void                        tl_close(void *, xdg_toplevel *) {}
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
    else if (!strcmp(iface, wl_data_device_manager_interface.name))
        app->ddm = (wl_data_device_manager *)wl_registry_bind(r, name,
                                                              &wl_data_device_manager_interface, 3);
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

static void app_map(App &app, int x = 0, int y = 0)
{
    app.surf = wl_compositor_create_surface(app.compositor);
    app.xs   = xdg_wm_base_get_xdg_surface(app.wm_base, app.surf);
    xdg_surface_add_listener(app.xs, &xs_listener, &app);
    app.tl = xdg_surface_get_toplevel(app.xs);
    xdg_toplevel_add_listener(app.tl, &tl_listener, &app);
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
    if (x || y) xdg_surface_set_window_geometry(app.xs, x, y, W - x, H - y);
    wl_surface_attach(app.surf, app.buf, 0, 0);
    wl_surface_damage_buffer(app.surf, 0, 0, W, H);
    wl_surface_commit(app.surf);
    wl_display_roundtrip(app.dpy);
}

// ---- viewer
static int                             vfd = -1;
static std::vector<uint8_t>            vin;
static std::map<std::string, uint32_t> id_by_app;
static std::map<uint32_t, int>         msg_count; // by message type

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
        msg_count[h.msg_type]++;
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

static void key(uint32_t surface_id, uint32_t code, uint32_t state, int fd = -1)
{
    xwm_input_key k{};
    k.surface_id = surface_id;
    k.key        = code;
    k.state      = state;
    xwm_send(fd >= 0 ? fd : vfd, XWM_MSG_INPUT_KEY, &k, sizeof(k));
}
static void mods(uint32_t depressed, uint32_t surface_id = 0)
{
    xwm_input_key k{};
    k.surface_id     = surface_id;
    k.key            = XWM_KEY_MODIFIERS_ONLY;
    k.mods_depressed = depressed;
    xwm_send(vfd, XWM_MSG_INPUT_KEY, &k, sizeof(k));
}
static void ptr(uint32_t surface_id, uint32_t type, uint32_t button = 0,
                uint32_t button_state = WL_POINTER_BUTTON_STATE_PRESSED, int fd = -1, int x = 5,
                int y = 5)
{
    xwm_input_ptr p{};
    p.surface_id   = surface_id;
    p.event_type   = type;
    p.x            = wl_fixed_from_int(x);
    p.y            = wl_fixed_from_int(y);
    p.button       = button;
    p.button_state = button_state;
    if (fd < 0) fd = vfd;
    if (type == XWM_PTR_SCROLL) {
        struct {
            xwm_input_ptr  header;
            xwm_ptr_scroll scroll;
        } frame{p, {}};
        frame.scroll.flags    = XWM_SCROLL_VALUE;
        frame.scroll.value[0] = wl_fixed_from_int(1);
        xwm_send(fd, XWM_MSG_INPUT_PTR, &frame, sizeof(frame));
    } else {
        xwm_send(fd, XWM_MSG_INPUT_PTR, &p, sizeof(p));
    }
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

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", argv[1]);
    auto attach = [&] {
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0 || connect(fd, (sockaddr *)&addr, sizeof(addr)) < 0) return -1;
        xwm_msg_header ack{XWM_MSG_ATTACH_ACK, 0};
        write_all(fd, &ack, sizeof(ack));
        return fd;
    };
    vfd = attach();
    if (vfd < 0) return 1;

    App a, b;
    a.name = "seat-test-A";
    b.name = "seat-test-B";
    apps   = {&a, &b};
    if (!app_start(a, 1) || !app_start(b, 2)) {
        fprintf(stderr, "test_seat_clients: app setup failed\n");
        return 1;
    }

    // ---- 1. creating toplevels moves keyboard focus to the newest
    app_map(a, 3, 7);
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

    key(0, KEY_A, 0); // release, so later steps start with no keys held
    settle(100);

    // ---- 4. surface_id 0: current focus
    a.clear(), b.clear();
    key(0, KEY_C, 1);
    CHECK(wait_for([&] { return total(a, "key") == 1; }), "step 4: focus-less key not sent to A");
    settle(100);
    CHECK(total(b, "key") == 0, "step 4: B got the key");

    key(0, KEY_C, 0); // release, so later steps start with no keys held
    settle(100);

    // ---- 5. pointer goes to the entered client only
    a.clear(), b.clear();
    ptr(b.surface_id, XWM_PTR_ENTER);
    ptr(b.surface_id, XWM_PTR_MOTION);
    ptr(b.surface_id, XWM_PTR_BUTTON, BTN_LEFT);
    ptr(b.surface_id, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    CHECK(wait_for([&] { return b.ptr_count("button") == 2; }), "step 5: B's pointer not driven");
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

    // ---- 8. enter reports held keys
    key(b.surface_id, KEY_X, 1); // held, focus on B
    settle(100);                 // let A's leave arrive before clearing
    a.clear(), b.clear();
    key(a.surface_id, KEY_Y, 1); // focus moves to A while X is held
    CHECK(wait_for([&] { return a.kbds[0]->count("key") == 1; }), "step 8: A did not get its key");
    {
        auto &e = a.kbds[0]->evs;
        CHECK(!e.empty() && e[0].what == "enter" && e[0].keys == std::vector<uint32_t>{KEY_X},
              "step 8: A's enter did not report KEY_X as held (%zu keys)",
              e.empty() ? (size_t)0 : e[0].keys.size());
    }
    key(a.surface_id, KEY_X, 0);
    key(a.surface_id, KEY_Y, 0);
    settle(100);

    // ---- 9. key for a surface that doesn't exist
    a.clear(), b.clear();
    key(999999, KEY_Z, 1);
    settle(150);
    CHECK(total(a, "key") == 0 && total(b, "key") == 0, "step 9: stale-surface key delivered");

    // ---- 10. modifiers-only update naming a surface moves focus
    a.clear(), b.clear();
    mods(1, b.surface_id);
    CHECK(wait_for([&] { return b.kbds[0]->count("enter") == 1; }),
          "step 10: modifiers for B did not focus B");
    settle(100);
    // A has two keyboards by now (step 6): one leave each
    CHECK(total(a, "leave") == (int)a.kbds.size(), "step 10: A got %d leave", total(a, "leave"));
    {
        auto &e = b.kbds[0]->evs;
        CHECK(e.size() >= 2 && e[1].what == "mods" && e[1].a == 1,
              "step 10: B's enter not followed by mods(Shift)");
    }
    mods(0, b.surface_id);
    settle(100);

    // ---- 11. implicit grab: drag from B over A
    ptr(b.surface_id, XWM_PTR_ENTER);
    settle(100);
    a.clear(), b.clear();
    ptr(b.surface_id, XWM_PTR_BUTTON, BTN_LEFT);
    ptr(a.surface_id, XWM_PTR_ENTER);  // deferred
    ptr(a.surface_id, XWM_PTR_MOTION); // coordinates for A: dropped
    CHECK(wait_for([&] { return b.ptr_count("button") == 1; }), "step 11: press not on B");
    settle(100);
    CHECK(a.ptr_evs.empty() && b.ptr_count("leave") == 0,
          "step 11: focus moved during the grab (A %zu events, B leave %d)", a.ptr_evs.size(),
          b.ptr_count("leave"));
    ptr(a.surface_id, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    CHECK(wait_for([&] { return b.ptr_count("button") == 2 && a.ptr_count("enter") == 1; }),
          "step 11: release B %d, deferred enter on A %d", b.ptr_count("button"),
          a.ptr_count("enter"));
    CHECK(b.ptr_evs.size() >= 2 && b.ptr_evs[1].what == "button" &&
              b.ptr_evs[1].b == WL_POINTER_BUTTON_STATE_RELEASED && b.ptr_count("leave") == 1,
          "step 11: B did not get the release before leave");
    CHECK(a.ptr_count("motion") == 0 && a.ptr_count("button") == 0,
          "step 11: A got grabbed events");

    // A release still belongs to the grab even if its target has disappeared.
    a.clear();
    ptr(a.surface_id, XWM_PTR_BUTTON, BTN_LEFT);
    ptr(999999, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    CHECK(wait_for([&] { return a.ptr_count("button") == 2; }),
          "step 11: lost release for a stale target");

    // ---- 12. motion naming another surface retargets focus
    a.clear(), b.clear();
    ptr(b.surface_id, XWM_PTR_MOTION);
    CHECK(wait_for([&] { return b.ptr_count("enter") == 1; }), "step 12: motion did not retarget");
    settle(100);
    CHECK(a.ptr_count("leave") == 1 && b.ptr_count("motion") == 0,
          "step 12: A leave %d, B motion %d (enter carries the position)", a.ptr_count("leave"),
          b.ptr_count("motion"));

    // ---- 13. re-entering the focused surface
    b.clear();
    ptr(b.surface_id, XWM_PTR_ENTER);
    CHECK(wait_for([&] { return b.ptr_count("motion") == 1; }), "step 13: no motion");
    settle(100);
    CHECK(b.ptr_count("enter") == 0, "step 13: second enter without a leave");

    // ---- 14. pointer bound by the pointer-focused client
    b.clear();
    wl_pointer *late_ptr = wl_seat_get_pointer(b.seat);
    wl_pointer_add_listener(late_ptr, &p_listener, &b);
    CHECK(wait_for([&] { return b.ptr_count("enter") == 1; }),
          "step 14: late pointer got no enter");

    // ---- 15. a new primary viewer: keys held through the old one are released
    int v2 = attach();
    if (v2 < 0) return 1;
    key(b.surface_id, KEY_Q, 1); // held via viewer 1
    settle(100);
    a.clear(), b.clear();
    key(b.surface_id, KEY_W, 1, v2); // viewer 2 claims primary
    CHECK(wait_for([&] { return total(b, "key") >= 2 * 2; }), "step 15: B got %d key events",
          total(b, "key"));
    {
        auto &e         = b.kbds[0]->evs;
        int   q_release = -1, w_press = -1;
        for (int i = 0; i < (int)e.size(); ++i) {
            if (e[i].what == "key" && e[i].a == KEY_Q && e[i].b == 0) q_release = i;
            if (e[i].what == "key" && e[i].a == KEY_W && e[i].b == 1) w_press = i;
        }
        CHECK(q_release >= 0 && w_press > q_release,
              "step 15: held KEY_Q not released before the new primary's key");
    }
    // Viewer 1's late keyboard leave sends releases and a modifier reset.
    a.clear(), b.clear();
    key(a.surface_id, KEY_Q, 0);
    mods(0, a.surface_id);
    settle(100);
    CHECK(total(b, "leave") == 0 && total(b, "key") == 0 && total(b, "mods") == 0 &&
              total(a, "enter") == 0,
          "step 15: stale keyboard leave interrupted viewer 2");

    // Viewer 1 returns with Shift already down. Only the press takes control.
    mods(1, a.surface_id);
    settle(100);
    CHECK(total(a, "enter") == 0 && total(b, "key") == 0 && total(b, "mods") == 0,
          "step 15: Shift alone reclaimed primary");
    key(a.surface_id, KEY_R, 1);
    CHECK(wait_for([&] { return total(a, "key") >= 2 && total(b, "leave") >= 2; }),
          "step 15: viewer 1 did not reclaim focus");
    for (auto *kbd : b.kbds) {
        auto &e = kbd->evs;
        CHECK(kbd->count("key") == 1 && e[0].what == "key" && e[0].a == KEY_W && e[0].b == 0,
              "step 15: expected one W release before focus moved");
    }
    for (auto *kbd : a.kbds) {
        auto &e = kbd->evs;
        CHECK(e.size() >= 3 && e[0].what == "enter" && e[0].keys.empty() && e[1].what == "mods" &&
                  e[1].a == 1 && e[2].what == "key" && e[2].a == KEY_R && e[2].b == 1,
              "step 15: first key after takeover was not Shift+R");
    }
    key(a.surface_id, KEY_R, 0);
    mods(0, a.surface_id);
    CHECK(wait_for([&] { return total(a, "mods") >= 4; }), "step 15: Shift not cleared");
    key(b.surface_id, KEY_W, 0, v2); // stale release
    // Stale pointer events from viewer 1 must leave viewer 2 in control.
    a.clear(), b.clear();
    key(b.surface_id, KEY_W, 1, v2);
    CHECK(wait_for([&] { return total(b, "key") == 2; }), "step 15: W not held");
    b.clear();
    ptr(999999, XWM_PTR_ENTER);
    ptr(999999, XWM_PTR_MOTION);
    ptr(999999, XWM_PTR_BUTTON, BTN_LEFT);
    ptr(999999, XWM_PTR_AXIS);
    ptr(999999, XWM_PTR_SCROLL);
    ptr(0, XWM_PTR_ENTER);
    ptr(0, XWM_PTR_BUTTON, BTN_LEFT);
    settle(100);
    CHECK(total(b, "key") == 0 && total(b, "leave") == 0,
          "step 15: stale pointer event interrupted viewer 2");
    key(b.surface_id, KEY_W, 0, v2);
    CHECK(wait_for([&] { return total(b, "key") == 2; }), "step 15: W release lost");
    for (auto *kbd : b.kbds) {
        auto &e = kbd->evs;
        CHECK(e.size() == 1 && e[0].what == "key" && e[0].a == KEY_W && e[0].b == 0,
              "step 15: expected only viewer 2's W release");
    }
    ptr(a.surface_id, XWM_PTR_ENTER);
    CHECK(wait_for([&] { return a.ptr_count("enter") == 1; }),
          "step 15: valid pointer enter did not reclaim control");

    // Viewer 2 moves over A while secondary, takes control by typing on B,
    // then clicks without moving again. A's image starts at (3, 7).
    a.clear();
    ptr(a.surface_id, XWM_PTR_MOTION, 0, 0, v2, 17, 11);
    key(b.surface_id, KEY_W, 1, v2);
    key(b.surface_id, KEY_W, 0, v2);
    CHECK(wait_for([&] { return a.ptr_count("leave") == 1; }), "step 15: no leave on takeover");
    a.clear();
    ptr(a.surface_id, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED, v2);
    ptr(a.surface_id, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED, v2);
    CHECK(wait_for([&] { return a.ptr_count("button") == 2; }), "step 15: click lost");
    CHECK(a.ptr_evs.size() == 3 && a.ptr_evs[0].what == "enter" &&
              a.ptr_evs[0].x == wl_fixed_from_int(20) && a.ptr_evs[0].y == wl_fixed_from_int(18) &&
              a.ptr_evs[1].what == "button" && a.ptr_evs[1].b == WL_POINTER_BUTTON_STATE_PRESSED,
          "step 15: expected enter at (20, 18) before the first press");

    // ---- 16. the old viewer takes primary back with a click: its motion
    // alone isn't forwarded (and doesn't claim); a button press claims
    // primary, enters B where viewer 1's pointer is, then presses.
    a.clear(), b.clear();
    ptr(b.surface_id, XWM_PTR_MOTION);
    settle(150);
    CHECK(b.ptr_count("motion") == 0 && b.ptr_count("enter") == 0,
          "step 16: non-primary motion reached B (%d motion, %d enter)", b.ptr_count("motion"),
          b.ptr_count("enter"));
    ptr(b.surface_id, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    ptr(b.surface_id, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    // (B has two wl_pointers since step 14: each event arrives twice.)
    CHECK(wait_for([&] { return b.ptr_count("button") == 4; }),
          "step 16: B got %d button events from the reclaiming click", b.ptr_count("button"));
    {
        int enter = -1, press = -1;
        for (int i = 0; i < (int)b.ptr_evs.size(); ++i) {
            if (b.ptr_evs[i].what == "enter" && enter < 0) enter = i;
            if (b.ptr_evs[i].what == "button" && b.ptr_evs[i].b == 1 && press < 0) press = i;
        }
        CHECK(enter >= 0 && press > enter && b.ptr_evs[enter].x == wl_fixed_from_int(5) &&
                  b.ptr_evs[enter].y == wl_fixed_from_int(5),
              "step 16: expected enter at (5, 5) before the reclaiming press");
    }
    // The server handles a viewer's messages in order, so the motion sent
    // before the click has been processed by now: it must not have been
    // forwarded (or claimed primary) late either.
    CHECK(b.ptr_count("motion") == 0, "step 16: non-primary motion forwarded (%d)",
          b.ptr_count("motion"));
    // ... and viewer 2's pointer motion no longer reaches the apps.
    b.clear();
    ptr(b.surface_id, XWM_PTR_MOTION, 0, 0, v2, 9, 9);
    settle(150);
    CHECK(b.ptr_count("motion") == 0, "step 16: old primary's motion still delivered");
    close(v2);
    settle(100);

    // ---- 17. serials: move needs a held button press's serial; the
    // clipboard needs keyboard focus (or a recent input serial)
    {
        viewer_pump();
        int moves = msg_count[XWM_MSG_SURFACE_MOVE];
        xdg_toplevel_move(b.tl, b.seat, 12345); // never sent to B
        settle(150);
        viewer_pump();
        CHECK(msg_count[XWM_MSG_SURFACE_MOVE] == moves, "step 17: move with a bogus serial");
        // The viewer's window was resized: B is configured at that size.
        {
            xwm_surface_configure c{};
            c.surface_id = b.surface_id;
            c.width      = 300;
            c.height     = 200;
            xwm_send(vfd, XWM_MSG_SURFACE_CONFIGURE, &c, sizeof(c));
        }
        CHECK(wait_for([&] { return b.cfg_w == 300 && b.cfg_h == 200; }),
              "step 17: viewer's configure not sent to B");
        b.clear();
        ptr(b.surface_id, XWM_PTR_ENTER);
        ptr(b.surface_id, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
        CHECK(wait_for([&] { return b.ptr_count("button") >= 1; }), "step 17: no press on B");
        int      cfgs  = b.tl_configures;
        uint32_t press = 0;
        for (auto &e : b.ptr_evs)
            if (e.what == "button" && e.b == 1) press = e.serial;
        xdg_toplevel_move(b.tl, b.seat, press);
        settle(150);
        viewer_pump();
        CHECK(msg_count[XWM_MSG_SURFACE_MOVE] == moves + 1,
              "step 17: move with the press's serial not forwarded");
        // ... and the move leaves B's size alone (no 0x0 configure)
        CHECK(b.tl_configures == cfgs && b.cfg_w == 300 && b.cfg_h == 200,
              "step 17: move reconfigured B");
        ptr(b.surface_id, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        settle(100);
        // ... and not after the release
        xdg_toplevel_move(b.tl, b.seat, press);
        settle(150);
        viewer_pump();
        CHECK(msg_count[XWM_MSG_SURFACE_MOVE] == moves + 1, "step 17: move after the release");

        // A grab needs the press of a button that is *still* held: with
        // left and right pressed, then left released, left's serial no
        // longer starts a move; right's does.
        b.clear();
        ptr(b.surface_id, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
        ptr(b.surface_id, XWM_PTR_BUTTON, BTN_RIGHT, WL_POINTER_BUTTON_STATE_PRESSED);
        ptr(b.surface_id, XWM_PTR_BUTTON, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        CHECK(wait_for([&] { return b.ptr_count("button") >= 3; }), "step 17: no presses on B");
        uint32_t left = 0, right = 0;
        for (auto &e : b.ptr_evs) {
            if (e.what == "button" && e.b == 1 && e.a == BTN_LEFT && !left) left = e.serial;
            if (e.what == "button" && e.b == 1 && e.a == BTN_RIGHT && !right) right = e.serial;
        }
        viewer_pump();
        int m2 = msg_count[XWM_MSG_SURFACE_MOVE];
        xdg_toplevel_move(b.tl, b.seat, left);
        settle(150);
        viewer_pump();
        CHECK(msg_count[XWM_MSG_SURFACE_MOVE] == m2,
              "step 17: move with a released press's serial");
        xdg_toplevel_move(b.tl, b.seat, right);
        settle(150);
        viewer_pump();
        CHECK(msg_count[XWM_MSG_SURFACE_MOVE] == m2 + 1,
              "step 17: move with the held press refused");
        ptr(b.surface_id, XWM_PTR_BUTTON, BTN_RIGHT, WL_POINTER_BUTTON_STATE_RELEASED);
        settle(100);

        // Keyboard focus is on B: A can't set the selection with a bogus
        // serial, nor with its last keyboard enter's (not user input): its
        // source is cancelled.  B can.
        key(b.surface_id, KEY_S, 1);
        key(b.surface_id, KEY_S, 0);
        settle(100);
        if (a.ddm && b.ddm) {
            int offers          = msg_count[XWM_MSG_SEL_OFFER];
            ds_cancelled        = 0;
            wl_data_device *dda = wl_data_device_manager_get_data_device(a.ddm, a.seat);
            wl_data_source *sa  = wl_data_device_manager_create_data_source(a.ddm);
            wl_data_source_add_listener(sa, &ds_listener, nullptr);
            wl_data_source_offer(sa, "text/plain");
            wl_data_device_set_selection(dda, sa, 54321);
            CHECK(wait_for([] { return ds_cancelled > 0; }),
                  "step 17: unfocused client's selection not refused");
            uint32_t a_enter = 0;
            for (auto &e : a.kbds[0]->evs)
                if (e.what == "enter") a_enter = e.serial;
            if (!a_enter) { // A's events were cleared: its focus came in an earlier step
                key(a.surface_id, KEY_A, 1);
                key(a.surface_id, KEY_A, 0);
                key(b.surface_id, KEY_B, 1); // focus back to B
                key(b.surface_id, KEY_B, 0);
                wait_for([&] { return total(a, "leave") > 0; });
                for (auto &e : a.kbds[0]->evs)
                    if (e.what == "enter") a_enter = e.serial;
            }
            ds_cancelled        = 0;
            wl_data_source *sa2 = wl_data_device_manager_create_data_source(a.ddm);
            wl_data_source_add_listener(sa2, &ds_listener, nullptr);
            wl_data_source_offer(sa2, "text/plain");
            wl_data_device_set_selection(dda, sa2, a_enter);
            CHECK(a_enter != 0 && wait_for([] { return ds_cancelled > 0; }),
                  "step 17: selection with a keyboard-enter serial not refused");
            viewer_pump();
            CHECK(msg_count[XWM_MSG_SEL_OFFER] == offers, "step 17: refused selection offered");
            wl_data_device *ddb = wl_data_device_manager_get_data_device(b.ddm, b.seat);
            wl_data_source *sb  = wl_data_device_manager_create_data_source(b.ddm);
            wl_data_source_add_listener(sb, &ds_listener, nullptr);
            wl_data_source_offer(sb, "text/plain");
            wl_data_device_set_selection(ddb, sb, 0);
            settle(150);
            viewer_pump();
            CHECK(msg_count[XWM_MSG_SEL_OFFER] == offers + 1,
                  "step 17: focused client's selection not offered");
        } else {
            CHECK(false, "step 17: no wl_data_device_manager");
        }
    }

    // ---- 18. Detach while typing Shift+R with an implicit grab on A.
    for (bool promote : {true, false}) {
        int successor = promote ? attach() : -1;
        if (promote && successor < 0) return 1;
        a.clear(), b.clear();
        ptr(a.surface_id, XWM_PTR_ENTER);
        ptr(a.surface_id, XWM_PTR_BUTTON, BTN_LEFT);
        key(a.surface_id, KEY_LEFTSHIFT, 1);
        mods(1);
        key(a.surface_id, KEY_R, 1);
        Kbd *kbd = a.kbds[0];
        CHECK(wait_for([&] { return kbd->count("key") == 2 && a.ptr_count("button") == 1; }),
              "step 18: A did not receive the presses");

        if (promote) {
            ptr(a.surface_id, XWM_PTR_MOTION, 0, 0, successor, 13, 19);
            settle(100);
        }
        a.clear();
        close(vfd);
        // Wait before reattaching: the app must stop repeating even if nobody returns.
        CHECK(wait_for([&] { return a.ptr_count("leave") == 1; }),
              "step 18: no pointer leave on disconnect (promotion=%d)", promote);
        int shift = 0, repeat = 0, reset = 0, button = 0;
        for (const auto &e : kbd->evs) {
            shift += e.what == "key" && e.a == KEY_LEFTSHIFT && e.b == 0;
            repeat += e.what == "key" && e.a == KEY_R && e.b == 0;
            reset += e.what == "mods" && e.a == 0;
        }
        for (const auto &e : a.ptr_evs) button += e.what == "button" && e.a == BTN_LEFT && e.b == 0;
        CHECK(shift == 1 && repeat == 1 && reset == 1 && button == 1,
              "step 18: promotion=%d releases Shift=%d R=%d mods=%d left=%d", promote, shift,
              repeat, reset, button);

        vfd = promote ? successor : attach();
        if (vfd < 0) return 1;
        if (promote) {
            a.clear();
            ptr(a.surface_id, XWM_PTR_SCROLL);
            CHECK(wait_for([&] { return a.ptr_count("axis") == 1; }), "step 18: scroll lost");
            CHECK(a.ptr_evs.size() == 2 && a.ptr_evs[0].what == "enter" &&
                      a.ptr_evs[0].x == wl_fixed_from_int(16) &&
                      a.ptr_evs[0].y == wl_fixed_from_int(26) && a.ptr_evs[1].what == "axis",
                  "step 18: expected enter at (16, 26) before the first scroll");
        }
        ptr(b.surface_id, XWM_PTR_ENTER);
        key(b.surface_id, KEY_T, 1);
        key(b.surface_id, KEY_T, 0);
        CHECK(wait_for([&] { return b.ptr_count("enter") && total(b, "key") == 4; }),
              "step 18: B did not receive fresh input");
        for (const auto &e : b.kbds[0]->evs) {
            if (e.what == "enter") CHECK(e.keys.empty(), "step 18: stuck keys");
            if (e.what == "mods") CHECK(e.a == 0, "step 18: stuck modifiers");
        }
    }

    // ---- 7. focused surface destroyed (focus A first)
    a.clear();
    key(a.surface_id, KEY_F, 1);
    key(a.surface_id, KEY_F, 0);
    CHECK(wait_for([&] { return a.kbds[0]->count("enter") >= 1; }), "step 7: A not focused");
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
        if (app == &b) wl_pointer_release(late_ptr);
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
