/*
 * test_primary_env: the session's output and keymap follow the primary viewer.
 *
 * This process is a Wayland app (wl_output, wl_keyboard, an xdg_toplevel)
 * and two viewers, A (primary: it connects first) and B.
 *
 *  1. Defaults: the app's wl_output is 1920x1080 scale 1; its surface gets
 *     wl_surface.enter once it shows content.
 *  2. B (not primary) reports an output: nothing changes for the app.
 *  3. A reports 2560x1440@144Hz scale 2: the app's wl_output updates, and the
 *     toplevel gets configure_bounds 1280x720 plus its last configure again.
 *  4. A sends a German keymap with repeat 33/250: the app's keyboard gets it
 *     (evdev KEY_Y produces 'z') and the repeat info.
 *  5. B sends an invalid keymap, then a French one: neither reaches the app.
 *  6. Modifiers: A sends Shift as a modifiers-only update, then a key.  The app
 *     sees Shift then the key, and no modifier reset or bogus 0xFFFFFFFF key.
 *  7. B sends input and becomes primary: B's output (800x600) and French
 *     keymap (KEY_Q produces 'a') take over.
 *  8. B disconnects: A is promoted and its output and keymap come back.
 *  9. Scale-2 buffer with a window-geometry crop: viewer A's FRAME has
 *     buffer_scale 2 and the crop is applied in buffer pixels.
 * 10. Binding a second wl_output later sends wl_surface.enter for it.
 * 11. An output scale above 8 (Wayland sets no limit) is accepted.
 * 12. An absurd repeat rate is clamped (1000/s) before apps see it.
 * 13. A burst of 20 keymaps is rate-limited: the app ends up with the last
 *     one, after far fewer than 20 keymap events.
 * 14. NO_KEYMAP from the primary viewer: apps fall back to the built-in (us).
 * 15. A scale-2 cursor surface: CURSOR carries buffer scale 2 and the
 *     logical hotspot; committing scale 1 without a new buffer resends it
 *     at scale 1.  set_cursor needs the latest enter's serial: one with
 *     another serial is ignored.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_primary_env <viewer-socket-path>
 */
#include "../common/frame_codec.hpp"
#include "../xdg-shell-client.h"
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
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
            fprintf(stderr, "test_primary_env: FAIL line %d: ", __LINE__);                         \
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

// ----------------------------------------------------------------- app state
static wl_display    *dpy;
static wl_registry   *registry;
static wl_compositor *compositor;
static wl_shm        *shm;
static xdg_wm_base   *wm_base;
static wl_seat       *seat;
static uint32_t       output_name_id;

struct OutputSeen {
    int32_t width = 0, height = 0, refresh = 0, scale = 0;
    int     done = 0, modes = 0;
};
static std::map<wl_output *, OutputSeen> outputs_seen;
static int                               enters = 0;
static std::vector<wl_output *>          entered;

static int32_t bounds_w = -1, bounds_h = -1;
static int     bounds_events = 0, toplevel_configures = 0, surface_configures = 0;

static int         keymaps = 0;
static std::string last_keymap;
static int32_t     rep_rate = -1, rep_delay = -1;
struct KeyEv {
    uint32_t key, state;
};
struct ModEv {
    uint32_t depressed, latched, locked, group;
};
static std::vector<KeyEv> keys;
static std::vector<ModEv> mods;

static void out_geometry(void *, wl_output *, int32_t, int32_t, int32_t, int32_t, int32_t,
                         const char *, const char *, int32_t)
{
}
static void out_mode(void *, wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh)
{
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    auto &s = outputs_seen[o];
    s.width = w, s.height = h, s.refresh = refresh, s.modes++;
}
static void out_done(void *, wl_output *o) { outputs_seen[o].done++; }
static void out_scale(void *, wl_output *o, int32_t f) { outputs_seen[o].scale = f; }
static void out_name(void *, wl_output *, const char *) {}
static void out_desc(void *, wl_output *, const char *) {}
static const wl_output_listener out_listener = {out_geometry, out_mode, out_done,
                                                out_scale,    out_name, out_desc};

static void surf_enter(void *, wl_surface *, wl_output *o)
{
    enters++;
    entered.push_back(o);
}
static void                      surf_leave(void *, wl_surface *, wl_output *) {}
static const wl_surface_listener surf_listener = {surf_enter, surf_leave, nullptr, nullptr};

static void ping(void *, xdg_wm_base *b, uint32_t s) { xdg_wm_base_pong(b, s); }
static const xdg_wm_base_listener wm_listener = {ping};
static void                       xs_configure(void *, xdg_surface *s, uint32_t serial)
{
    surface_configures++;
    xdg_surface_ack_configure(s, serial);
}
static const xdg_surface_listener xs_listener = {xs_configure};
static void                       tl_configure(void *, xdg_toplevel *, int32_t, int32_t, wl_array *)
{
    toplevel_configures++;
}
static void tl_close(void *, xdg_toplevel *) {}
static void tl_bounds(void *, xdg_toplevel *, int32_t w, int32_t h)
{
    bounds_w = w, bounds_h = h, bounds_events++;
}
static void                        tl_caps(void *, xdg_toplevel *, wl_array *) {}
static const xdg_toplevel_listener tl_listener = {tl_configure, tl_close, tl_bounds, tl_caps};

static void kb_keymap(void *, wl_keyboard *, uint32_t format, int32_t fd, uint32_t size)
{
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        void *m = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m != MAP_FAILED) {
            last_keymap.assign((const char *)m, strnlen((const char *)m, size));
            munmap(m, size);
            keymaps++;
        }
    }
    close(fd);
}
// wl_pointer: only the enter serial matters (set_cursor needs it)
static uint32_t ptr_enter_serial = 0;
static int      ptr_enters       = 0;
static void     p_enter(void *, wl_pointer *, uint32_t serial, wl_surface *, wl_fixed_t, wl_fixed_t)
{
    ptr_enter_serial = serial;
    ptr_enters++;
}
static void p_leave(void *, wl_pointer *, uint32_t, wl_surface *) {}
static void p_motion(void *, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t) {}
static void p_button(void *, wl_pointer *, uint32_t, uint32_t, uint32_t, uint32_t) {}
static void p_axis(void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {}
static void p_frame(void *, wl_pointer *) {}
static void p_axis_source(void *, wl_pointer *, uint32_t) {}
static void p_axis_stop(void *, wl_pointer *, uint32_t, uint32_t) {}
static void p_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) {}
static const wl_pointer_listener p_listener = {p_enter,       p_leave,     p_motion,
                                               p_button,      p_axis,      p_frame,
                                               p_axis_source, p_axis_stop, p_axis_discrete};

static void kb_enter(void *, wl_keyboard *, uint32_t, wl_surface *, wl_array *) {}
static void kb_leave(void *, wl_keyboard *, uint32_t, wl_surface *) {}
static void kb_key(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t key, uint32_t state)
{
    keys.push_back({key, state});
}
static void kb_mods(void *, wl_keyboard *, uint32_t, uint32_t d, uint32_t la, uint32_t lo,
                    uint32_t g)
{
    mods.push_back({d, la, lo, g});
}
static void kb_repeat(void *, wl_keyboard *, int32_t rate, int32_t delay)
{
    rep_rate = rate, rep_delay = delay;
}
static const wl_keyboard_listener kb_listener = {kb_keymap, kb_enter, kb_leave,
                                                 kb_key,    kb_mods,  kb_repeat};

static wl_output *bind_output()
{
    auto *o = (wl_output *)wl_registry_bind(registry, output_name_id, &wl_output_interface, 4);
    wl_output_add_listener(o, &out_listener, nullptr);
    return o;
}

static void reg_global(void *, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    if (!strcmp(iface, wl_compositor_interface.name))
        compositor = (wl_compositor *)wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = (wl_shm *)wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        wm_base = (xdg_wm_base *)wl_registry_bind(r, name, &xdg_wm_base_interface, 5);
        xdg_wm_base_add_listener(wm_base, &wm_listener, nullptr);
    } else if (!strcmp(iface, wl_seat_interface.name))
        seat = (wl_seat *)wl_registry_bind(r, name, &wl_seat_interface, 7);
    else if (!strcmp(iface, wl_output_interface.name))
        output_name_id = name;
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

// Dispatch app events until pred() holds or timeout_ms passes.
static bool wait_for(const std::function<bool()> &pred, int timeout_ms = 2000)
{
    long until = now_ms() + timeout_ms;
    while (!pred()) {
        if (now_ms() >= until) return false;
        wl_display_flush(dpy);
        pollfd p{wl_display_get_fd(dpy), POLLIN, 0};
        if (poll(&p, 1, 20) > 0) {
            if (wl_display_dispatch(dpy) < 0) return false;
        } else {
            wl_display_dispatch_pending(dpy);
        }
    }
    return true;
}
static void settle(int ms = 200)
{
    wait_for([] { return false; }, ms);
}

// ---------------------------------------------------------------- viewers
struct Viewer {
    int                                 fd = -1;
    std::vector<uint8_t>                in;
    std::map<uint32_t, xwm_framebuffer> fbs;
    xwm_frame                           last{};
    int                                 frames = 0;
    xwm_cursor                          cursor{};
    int                                 cursors = 0;
};

static bool viewer_connect(Viewer &v, const char *path)
{
    v.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (v.fd < 0 || connect(v.fd, (sockaddr *)&addr, sizeof(addr)) < 0) return false;
    xwm_msg_header ack{XWM_MSG_ATTACH_ACK, 0};
    return write_all(v.fd, &ack, sizeof(ack));
}

static void viewer_drain(Viewer &v)
{
    for (;;) {
        uint8_t buf[65536];
        ssize_t n = recv(v.fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n <= 0) break;
        v.in.insert(v.in.end(), buf, buf + n);
    }
    size_t off = 0;
    while (v.in.size() - off >= sizeof(xwm_msg_header)) {
        xwm_msg_header h;
        memcpy(&h, v.in.data() + off, sizeof(h));
        if (v.in.size() - off - sizeof(h) < h.payload_length) break;
        const uint8_t *pl = v.in.data() + off + sizeof(h);
        if (h.msg_type == XWM_MSG_FRAME && h.payload_length >= sizeof(xwm_frame)) {
            memcpy(&v.last, pl, sizeof(xwm_frame));
            xwm_apply_frame(v.fbs[v.last.surface_id], pl, h.payload_length, nullptr);
            v.frames++;
        } else if (h.msg_type == XWM_MSG_CURSOR && h.payload_length >= sizeof(xwm_cursor)) {
            memcpy(&v.cursor, pl, sizeof(xwm_cursor));
            v.cursors++;
        }
        off += sizeof(h) + h.payload_length;
    }
    v.in.erase(v.in.begin(), v.in.begin() + (ptrdiff_t)off);
}

static void send_output(Viewer &v, int32_t w, int32_t h, int32_t refresh, int32_t scale)
{
    xwm_viewer_output o{};
    o.width = w, o.height = h, o.refresh_mhz = refresh, o.scale = scale;
    o.phys_width_mm = 600, o.phys_height_mm = 340;
    strcpy(o.make, "test");
    strcpy(o.model, "panel");
    xwm_send(v.fd, XWM_MSG_VIEWER_OUTPUT, &o, sizeof(o));
}

static void send_keymap(Viewer &v, const std::string &text, int32_t rate, int32_t delay)
{
    xwm_viewer_keymap hdr{};
    hdr.format       = WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1;
    hdr.repeat_rate  = rate;
    hdr.repeat_delay = delay;
    hdr.keymap_size  = (uint32_t)text.size() + 1;
    std::vector<uint8_t> p(sizeof(hdr) + hdr.keymap_size);
    memcpy(p.data(), &hdr, sizeof(hdr));
    memcpy(p.data() + sizeof(hdr), text.c_str(), hdr.keymap_size);
    xwm_send(v.fd, XWM_MSG_VIEWER_KEYMAP, p.data(), (uint32_t)p.size());
}

static void send_key(Viewer &v, uint32_t key, uint32_t state, uint32_t depressed = 0)
{
    xwm_input_key k{};
    k.key            = key;
    k.state          = state;
    k.mods_depressed = depressed;
    xwm_send(v.fd, XWM_MSG_INPUT_KEY, &k, sizeof(k));
}

// ------------------------------------------------------------- keymap helpers
static std::string keymap_for(const char *layout)
{
    xkb_context   *ctx   = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    xkb_rule_names names = {"evdev", "pc105", layout, "", ""};
    xkb_keymap    *km    = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    std::string    out;
    if (km) {
        char *s = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
        out     = s ? s : "";
        free(s);
        xkb_keymap_unref(km);
    }
    xkb_context_unref(ctx);
    return out;
}

// The keysym the app's current keymap gives an evdev key, unshifted.
static xkb_keysym_t app_keysym(uint32_t evdev_key)
{
    xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    xkb_keymap *km = xkb_keymap_new_from_string(ctx, last_keymap.c_str(), XKB_KEYMAP_FORMAT_TEXT_V1,
                                                XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_keysym_t sym = XKB_KEY_NoSymbol;
    if (km) {
        xkb_state *st = xkb_state_new(km);
        sym           = xkb_state_key_get_one_sym(st, evdev_key + 8);
        xkb_state_unref(st);
        xkb_keymap_unref(km);
    }
    xkb_context_unref(ctx);
    return sym;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: test_primary_env <viewer-sock>\n");
        return 2;
    }
    alarm(40);

    Viewer a, b;
    if (!viewer_connect(a, argv[1])) return 1;
    // Make sure A is accepted (and so primary) before B connects.
    usleep(100 * 1000);
    if (!viewer_connect(b, argv[1])) return 1;

    dpy = wl_display_connect(nullptr);
    if (!dpy) return 1;
    registry = wl_display_get_registry(dpy);
    wl_registry_add_listener(registry, &reg_listener, nullptr);
    wl_display_roundtrip(dpy);
    if (!compositor || !shm || !wm_base || !seat || !output_name_id) {
        fprintf(stderr, "test_primary_env: missing globals\n");
        return 1;
    }
    wl_output *out1 = bind_output();
    auto      *kbd  = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(kbd, &kb_listener, nullptr);
    wl_display_roundtrip(dpy);

    // ---- 1. defaults
    CHECK(outputs_seen[out1].width == 1920 && outputs_seen[out1].height == 1080 &&
              outputs_seen[out1].scale == 1 && outputs_seen[out1].done >= 1,
          "step 1: default output %dx%d scale %d", outputs_seen[out1].width,
          outputs_seen[out1].height, outputs_seen[out1].scale);
    CHECK(keymaps == 1 && app_keysym(KEY_Y) == XKB_KEY_y, "step 1: default keymap is not us");

    wl_surface *surf = wl_compositor_create_surface(compositor);
    wl_surface_add_listener(surf, &surf_listener, nullptr);
    xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm_base, surf);
    xdg_surface_add_listener(xs, &xs_listener, nullptr);
    xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
    xdg_toplevel_add_listener(tl, &tl_listener, nullptr);
    wl_surface_commit(surf);
    CHECK(wait_for([] { return surface_configures >= 1; }), "step 1: no initial configure");

    const int W = 200, H = 100;
    size_t    size = (size_t)W * H * 4;
    int       mfd  = memfd_create("test-primary-env", MFD_CLOEXEC);
    if (mfd < 0 || ftruncate(mfd, (off_t)size) < 0) return 1;
    auto *px = (uint32_t *)mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) px[y * W + x] = 0xFF000000u | (uint32_t)(x << 8 | y);
    wl_shm_pool *pool = wl_shm_create_pool(shm, mfd, (int32_t)size);
    wl_buffer   *buf  = wl_shm_pool_create_buffer(pool, 0, W, H, W * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(mfd);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, W, H);
    wl_surface_commit(surf);
    CHECK(wait_for([] { return enters >= 1; }) && entered[0] == out1,
          "step 1: no wl_surface.enter for the output");

    // ---- 2. a non-primary viewer's output is ignored
    int modes_before = outputs_seen[out1].modes;
    send_output(b, 800, 600, 60000, 1);
    settle();
    CHECK(outputs_seen[out1].modes == modes_before,
          "step 2: non-primary viewer changed the output");

    // ---- 3. the primary viewer's output
    int tl_before = toplevel_configures, xs_before = surface_configures;
    send_output(a, 2560, 1440, 144000, 2);
    CHECK(wait_for([&] { return outputs_seen[out1].width == 2560; }),
          "step 3: output did not follow the primary viewer");
    wait_for([&] { return surface_configures > xs_before; });
    const auto &o3 = outputs_seen[out1];
    CHECK(o3.height == 1440 && o3.refresh == 144000 && o3.scale == 2,
          "step 3: output is %dx%d@%d scale %d", o3.width, o3.height, o3.refresh, o3.scale);
    CHECK(bounds_w == 1280 && bounds_h == 720, "step 3: configure_bounds %dx%d, want 1280x720",
          bounds_w, bounds_h);
    CHECK(toplevel_configures > tl_before && surface_configures > xs_before,
          "step 3: toplevel was not reconfigured");

    // ---- 4. the primary viewer's keymap and repeat settings
    std::string de = keymap_for("de"), fr = keymap_for("fr");
    if (de.empty() || fr.empty()) {
        fprintf(stderr, "test_primary_env: xkeyboard-config layouts de/fr unavailable\n");
        return 1;
    }
    int km_before = keymaps;
    send_keymap(a, de, 33, 250);
    CHECK(wait_for([&] { return keymaps > km_before; }), "step 4: keymap not forwarded");
    CHECK(app_keysym(KEY_Y) == XKB_KEY_z, "step 4: KEY_Y gives 0x%x, want z (de layout)",
          app_keysym(KEY_Y));
    CHECK(wait_for([] { return rep_rate == 33 && rep_delay == 250; }),
          "step 4: repeat info %d/%d, want 33/250", rep_rate, rep_delay);

    // ---- 5. invalid keymap, and a non-primary viewer's keymap: ignored
    km_before = keymaps;
    send_keymap(a, "this is not an xkb keymap", 33, 250);
    send_keymap(b, fr, 10, 500);
    settle();
    CHECK(keymaps == km_before, "step 5: invalid or non-primary keymap reached the app");
    CHECK(app_keysym(KEY_Y) == XKB_KEY_z, "step 5: keymap changed");

    // ---- 6. modifiers-only update, then a key
    keys.clear();
    mods.clear();
    send_key(a, XWM_KEY_MODIFIERS_ONLY, 0, /*Shift*/ 1);
    send_key(a, KEY_A, 1);
    send_key(a, KEY_A, 0);
    CHECK(wait_for([] { return keys.size() >= 2; }), "step 6: keys not delivered");
    settle(100);
    CHECK(mods.size() == 1 && mods[0].depressed == 1, "step 6: %zu modifier events (want 1: Shift)",
          mods.size());
    bool bogus = false;
    for (auto &k : keys) bogus |= k.key == XWM_KEY_MODIFIERS_ONLY;
    CHECK(keys.size() == 2 && keys[0].key == KEY_A && !bogus,
          "step 6: %zu key events, bogus 0xFFFFFFFF key: %d", keys.size(), bogus);

    // ---- 7. B takes over: its output and keymap apply
    km_before = keymaps;
    keys.clear();
    send_key(b, KEY_W, 1); // input claims primary
    CHECK(wait_for([&] { return outputs_seen[out1].width == 800; }),
          "step 7: new primary's output not applied (%d)", outputs_seen[out1].width);
    CHECK(outputs_seen[out1].height == 600 && outputs_seen[out1].scale == 1,
          "step 7: output %dx%d scale %d", outputs_seen[out1].width, outputs_seen[out1].height,
          outputs_seen[out1].scale);
    CHECK(bounds_w == 800 && bounds_h == 600, "step 7: bounds %dx%d", bounds_w, bounds_h);
    CHECK(wait_for([&] { return keymaps > km_before; }) && app_keysym(KEY_Q) == XKB_KEY_a,
          "step 7: new primary's keymap not applied");
    CHECK(wait_for([] { return rep_rate == 10 && rep_delay == 500; }), "step 7: repeat %d/%d",
          rep_rate, rep_delay);

    // Neither a late keyboard leave nor a malformed press can take back
    // the output, keymap or held W from B.
    km_before = keymaps;
    send_key(a, KEY_A, 0);
    send_key(a, XWM_KEY_MODIFIERS_ONLY, 0);
    xwm_input_key bad{};
    xwm_send(a.fd, XWM_MSG_INPUT_KEY, &bad, sizeof(bad) - 1);
    send_key(a, KEY_A, 99);
    send_key(a, KEY_MAX + 1, 1);
    bad.key        = KEY_A;
    bad.state      = WL_KEYBOARD_KEY_STATE_PRESSED;
    bad.surface_id = 999999;
    xwm_send(a.fd, XWM_MSG_INPUT_KEY, &bad, sizeof(bad));
    settle(150);
    CHECK(keys.size() == 1 && keys[0].key == KEY_W && keys[0].state == 1,
          "step 7: stale input interrupted W");
    CHECK(outputs_seen[out1].width == 800 && keymaps == km_before &&
              app_keysym(KEY_Q) == XKB_KEY_a && rep_rate == 10,
          "step 7: stale input changed B's environment");

    // ---- 8. B leaves: A is promoted, its settings return
    mods.clear();
    close(b.fd);
    CHECK(wait_for([&] { return outputs_seen[out1].width == 2560; }),
          "step 8: promoted viewer's output not re-applied");
    CHECK(wait_for([&] { return keymaps > km_before; }) && app_keysym(KEY_Y) == XKB_KEY_z,
          "step 8: promoted viewer's keymap not re-applied");

    for (const auto &m : mods)
        CHECK(m.depressed == 0, "step 8: promotion restored Shift after A's reset");

    // ---- 9. scale-2 buffer with a window-geometry crop
    viewer_drain(a);
    wl_surface_set_buffer_scale(surf, 2);
    xdg_surface_set_window_geometry(xs, 10, 5, 80, 40); // logical: 160x80 buffer pixels at 20,10
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, W, H);
    wl_surface_commit(surf);
    wl_display_roundtrip(dpy);
    long until = now_ms() + 2000;
    while (now_ms() < until && !(a.frames > 0 && a.last.buffer_scale == 2)) {
        usleep(20 * 1000);
        viewer_drain(a);
    }
    CHECK(a.last.buffer_scale == 2 && a.last.width == 160 && a.last.height == 80,
          "step 9: frame %ux%u scale %u, want 160x80 scale 2", a.last.width, a.last.height,
          a.last.buffer_scale);
    {
        auto &fb = a.fbs[a.last.surface_id];
        bool  ok = fb.width == 160 && fb.height == 80 && fb.scale == 2;
        for (int y = 0; ok && y < 80; ++y)
            ok = memcmp(&fb.pixels[(size_t)y * 160 * 4], &px[(size_t)(y + 10) * W + 20],
                        (size_t)160 * 4) == 0;
        CHECK(ok, "step 9: cropped scale-2 pixels wrong");
    }

    // ---- 10. a wl_output bound later gets wl_surface.enter
    int        enters_before = enters;
    wl_output *out2          = bind_output();
    CHECK(wait_for([&] { return enters > enters_before; }) && entered.back() == out2,
          "step 10: no enter for a later-bound output");
    CHECK(outputs_seen[out2].width == 2560 && outputs_seen[out2].scale == 2,
          "step 10: new output shows %dx%d scale %d", outputs_seen[out2].width,
          outputs_seen[out2].height, outputs_seen[out2].scale);

    // ---- 11. output scale above the old cap of 8
    send_output(a, 7680, 4320, 60000, 12);
    CHECK(wait_for([&] { return outputs_seen[out1].scale == 12; }),
          "step 11: output scale 12 not accepted (scale %d)", outputs_seen[out1].scale);

    // ---- 12. repeat rate clamped
    send_keymap(a, de, 2147483647, 2147483647);
    CHECK(wait_for([] { return rep_rate == 1000 && rep_delay == 10000; }),
          "step 12: repeat %d/%d, want clamped 1000/10000", rep_rate, rep_delay);

    // ---- 13. keymap burst is rate-limited, last one wins
    km_before = keymaps;
    for (int i = 0; i < 20; ++i) send_keymap(a, (i % 2) ? fr : de, 25, 600);
    settle(600);
    int burst_events = keymaps - km_before;
    CHECK(app_keysym(KEY_Q) == XKB_KEY_a, "step 13: last keymap of the burst (fr) not applied");
    CHECK(burst_events >= 1 && burst_events <= 5, "step 13: %d keymap events for a burst of 20",
          burst_events);
    printf("  keymap burst: %d keymap events for 20 reports\n", burst_events);

    // ---- 14. NO_KEYMAP: back to the built-in keymap
    km_before = keymaps;
    {
        xwm_viewer_keymap hdr{};
        hdr.format       = WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP;
        hdr.repeat_rate  = 25;
        hdr.repeat_delay = 600;
        xwm_send(a.fd, XWM_MSG_VIEWER_KEYMAP, &hdr, sizeof(hdr));
    }
    CHECK(wait_for([&] { return keymaps > km_before; }) && app_keysym(KEY_Y) == XKB_KEY_y &&
              app_keysym(KEY_Q) == XKB_KEY_q,
          "step 14: NO_KEYMAP did not restore the built-in keymap");

    // ---- 15. a scale-2 cursor: CURSOR carries the buffer scale and the
    // logical hotspot, so the viewer can show it at its logical size
    {
        wl_pointer *ptr = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(ptr, &p_listener, nullptr);
        // The pointer enters the app's surface (set_cursor needs that enter's
        // serial and pointer focus).
        {
            xwm_input_ptr pe{};
            pe.surface_id = a.last.surface_id;
            pe.event_type = XWM_PTR_ENTER;
            pe.x = pe.y = wl_fixed_from_int(3);
            xwm_send(a.fd, XWM_MSG_INPUT_PTR, &pe, sizeof(pe));
        }
        CHECK(wait_for([] { return ptr_enters > 0; }), "step 15: no pointer enter");
        const int CW = 32, CH = 32;
        size_t    csize = (size_t)CW * CH * 4;
        int       cfd   = memfd_create("test-cursor", MFD_CLOEXEC);
        CHECK(cfd >= 0 && ftruncate(cfd, (off_t)csize) == 0, "step 15: cursor buffer");
        wl_shm_pool *cpool = wl_shm_create_pool(shm, cfd, (int32_t)csize);
        wl_buffer   *cbuf =
            wl_shm_pool_create_buffer(cpool, 0, CW, CH, CW * 4, WL_SHM_FORMAT_ARGB8888);
        wl_surface *csurf = wl_compositor_create_surface(compositor);
        wl_shm_pool_destroy(cpool);
        close(cfd);
        viewer_drain(a);
        int before = a.cursors;
        // A serial that isn't the latest enter's is ignored: committing the
        // cursor's content then sends no CURSOR.
        wl_pointer_set_cursor(ptr, ptr_enter_serial + 1000, csurf, 4, 6);
        wl_surface_set_buffer_scale(csurf, 2);
        wl_surface_attach(csurf, cbuf, 0, 0);
        wl_surface_damage_buffer(csurf, 0, 0, CW, CH);
        wl_surface_commit(csurf);
        wl_display_roundtrip(dpy);
        usleep(200 * 1000);
        viewer_drain(a);
        CHECK(a.cursors == before, "step 15: set_cursor with a wrong serial was applied");
        // The enter's serial: the (already committed) cursor is sent.
        wl_pointer_set_cursor(ptr, ptr_enter_serial, csurf, 4, 6);
        wl_display_roundtrip(dpy);
        long cuntil = now_ms() + 2000;
        while (now_ms() < cuntil && !(a.cursors > before && a.cursor.width == 32)) {
            usleep(20 * 1000);
            viewer_drain(a);
        }
        CHECK(a.cursor.width == 32 && a.cursor.height == 32 && a.cursor.scale == 2 &&
                  a.cursor.hotspot_x == 4 && a.cursor.hotspot_y == 6,
              "step 15: CURSOR %ux%u scale %u hotspot %d,%d, want 32x32 scale 2 hotspot 4,6",
              a.cursor.width, a.cursor.height, a.cursor.scale, a.cursor.hotspot_x,
              a.cursor.hotspot_y);
        // A scale change committed without a new buffer: the same pixels,
        // now at scale 1, are sent again.
        before = a.cursors;
        wl_surface_set_buffer_scale(csurf, 1);
        wl_surface_commit(csurf);
        wl_display_roundtrip(dpy);
        cuntil = now_ms() + 2000;
        while (now_ms() < cuntil && !(a.cursors > before && a.cursor.scale == 1)) {
            usleep(20 * 1000);
            viewer_drain(a);
        }
        CHECK(a.cursors > before && a.cursor.scale == 1 && a.cursor.width == 32,
              "step 15: scale change without a buffer not sent (CURSOR scale %u)", a.cursor.scale);
        wl_pointer_set_cursor(ptr, ptr_enter_serial, nullptr, 0, 0);
        wl_surface_destroy(csurf);
        wl_buffer_destroy(cbuf);
        wl_pointer_release(ptr);
    }

    munmap(px, size);
    wl_buffer_destroy(buf);
    xdg_toplevel_destroy(tl);
    xdg_surface_destroy(xs);
    wl_surface_destroy(surf);
    wl_keyboard_release(kbd);
    wl_output_release(out1);
    wl_output_release(out2);
    wl_display_roundtrip(dpy);
    wl_display_disconnect(dpy);
    close(a.fd);

    if (failures) {
        fprintf(stderr, "test_primary_env: FAIL (%d checks)\n", failures);
        return 1;
    }
    printf("test_primary_env: OK\n");
    return 0;
}
