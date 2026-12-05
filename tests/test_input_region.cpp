/*
 * test_input_region: wl_surface.set_input_region reaches viewers, in the
 * coordinates of the image they have (cropped to the window geometry).
 *
 * The app maps a toplevel with a 200x150 buffer and window geometry
 * (10,10) 180x130, so viewer image coordinates are surface coordinates
 * minus (10,10), clipped to 180x130.
 *
 *  1. An input region set before the first buffer arrives with SURFACE_NEW:
 *     surface rect (10,10) 90x130 is image rect (0,0) 90x130.
 *  2. A region with a hole (add the whole buffer, subtract (50,50) 20x20):
 *     the viewer's rects cover the image except (40,40) 20x20.
 *  3. set_input_region(NULL): the viewer is told the whole surface again.
 *  4. A viewer attaching later gets the current region after SURFACE_NEW.
 *  5. A commit that changes nothing sends no SURFACE_INPUT_REGION.
 *  6. Extreme region coordinates don't upset the server; a region entirely
 *     outside the image is sent as "no input anywhere" (no rects).
 *  7. A scale-2 buffer whose cropped size isn't a multiple of 2 (the viewer
 *     shows it at scale 1): the region is sent in buffer pixels.
 * The region always arrives before the frame it goes with (steps 1, 2, 4).
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_input_region <viewer-socket-path>
 */
#include "../common/wire.hpp"
#include "../xdg-shell-client.h"
#include <wayland-client.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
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
            fprintf(stderr, "test_input_region: FAIL line %d: ", __LINE__);                        \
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
static wl_display    *dpy;
static wl_compositor *compositor;
static wl_shm        *shm;
static xdg_wm_base   *wm_base;
static bool           configured = false;

static void ping(void *, xdg_wm_base *b, uint32_t s) { xdg_wm_base_pong(b, s); }
static const xdg_wm_base_listener wm_listener = {ping};
static void                       xs_configure(void *, xdg_surface *s, uint32_t serial)
{
    configured = true;
    xdg_surface_ack_configure(s, serial);
}
static const xdg_surface_listener xs_listener = {xs_configure};
static void tl_configure(void *, xdg_toplevel *, int32_t, int32_t, wl_array *) {}
static void tl_close(void *, xdg_toplevel *) {}
static const xdg_toplevel_listener tl_listener = {tl_configure, tl_close, nullptr, nullptr};

static void reg_global(void *, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    if (!strcmp(iface, wl_compositor_interface.name))
        compositor = (wl_compositor *)wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = (wl_shm *)wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        wm_base = (xdg_wm_base *)wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(wm_base, &wm_listener, nullptr);
    }
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

// ---- viewers
struct Region {
    int                          count = 0; // SURFACE_INPUT_REGION messages
    uint32_t                     flags = XWM_INPUT_REGION_ALL;
    std::vector<xwm_region_rect> rects;
};
struct Viewer {
    int                             fd = -1;
    std::vector<uint8_t>            in;
    std::map<std::string, uint32_t> id_by_app;
    std::map<uint32_t, Region>      regions;
    std::vector<uint32_t>           order; // message types, in arrival order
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

static void viewer_pump(Viewer &v)
{
    for (;;) {
        uint8_t b[65536];
        ssize_t n = recv(v.fd, b, sizeof(b), MSG_DONTWAIT);
        if (n <= 0) break;
        v.in.insert(v.in.end(), b, b + n);
    }
    size_t off = 0;
    while (v.in.size() - off >= sizeof(xwm_msg_header)) {
        xwm_msg_header h;
        memcpy(&h, v.in.data() + off, sizeof(h));
        if (v.in.size() - off - sizeof(h) < h.payload_length) break;
        const uint8_t *pl = v.in.data() + off + sizeof(h);
        v.order.push_back(h.msg_type);
        if (h.msg_type == XWM_MSG_SURFACE_APP_ID &&
            h.payload_length >= sizeof(xwm_surface_app_id)) {
            xwm_surface_app_id sa;
            memcpy(&sa, pl, sizeof(sa));
            sa.app_id[sizeof(sa.app_id) - 1] = '\0';
            v.id_by_app[sa.app_id]           = sa.surface_id;
        } else if (h.msg_type == XWM_MSG_SURFACE_INPUT_REGION &&
                   h.payload_length >= sizeof(xwm_surface_input_region)) {
            xwm_surface_input_region r;
            memcpy(&r, pl, sizeof(r));
            Region &reg = v.regions[r.surface_id];
            reg.count++;
            reg.flags = r.flags;
            reg.rects.resize(r.num_rects);
            if (h.payload_length >= sizeof(r) + r.num_rects * sizeof(xwm_region_rect) &&
                r.num_rects)
                memcpy(reg.rects.data(), pl + sizeof(r), r.num_rects * sizeof(xwm_region_rect));
        }
        off += sizeof(h) + h.payload_length;
    }
    v.in.erase(v.in.begin(), v.in.begin() + (ptrdiff_t)off);
}

static std::vector<Viewer *> viewers;

// Dispatch the app and pump the viewers until pred() or the timeout.
static bool wait_for(const std::function<bool()> &pred, int timeout_ms = 2000)
{
    long until = now_ms() + timeout_ms;
    for (;;) {
        wl_display_flush(dpy);
        pollfd p{wl_display_get_fd(dpy), POLLIN, 0};
        if (poll(&p, 1, 5) > 0)
            wl_display_dispatch(dpy);
        else
            wl_display_dispatch_pending(dpy);
        for (auto *v : viewers) viewer_pump(*v);
        if (pred()) return true;
        if (now_ms() >= until) return false;
    }
}

// Index of the first message of `type` in v.order at or after `from`; -1 if none.
static int first_of(const Viewer &v, uint32_t type, size_t from = 0)
{
    for (size_t i = from; i < v.order.size(); ++i)
        if (v.order[i] == type) return (int)i;
    return -1;
}

// Does a rect in `rects` contain image point (x, y)?
static bool covers(const std::vector<xwm_region_rect> &rects, int x, int y)
{
    for (auto &r : rects)
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) return true;
    return false;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: test_input_region <viewer-sock>\n");
        return 2;
    }
    alarm(30);

    Viewer v1;
    if (!viewer_connect(v1, argv[1])) return 1;
    viewers = {&v1};

    dpy = wl_display_connect(nullptr);
    if (!dpy) return 1;
    wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &reg_listener, nullptr);
    wl_display_roundtrip(dpy);
    if (!compositor || !shm || !wm_base) {
        fprintf(stderr, "test_input_region: app setup failed\n");
        return 1;
    }

    const int W = 200, H = 150;
    size_t    size = (size_t)W * H * 4;
    int       fd   = memfd_create("test-input-region", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)size) < 0) return 1;
    wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    wl_buffer   *buf  = wl_shm_pool_create_buffer(pool, 0, W, H, W * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    wl_surface   *surf = wl_compositor_create_surface(compositor);
    xdg_surface  *xs   = xdg_wm_base_get_xdg_surface(wm_base, surf);
    xdg_toplevel *tl   = xdg_surface_get_toplevel(xs);
    xdg_surface_add_listener(xs, &xs_listener, nullptr);
    xdg_toplevel_add_listener(tl, &tl_listener, nullptr);
    xdg_toplevel_set_app_id(tl, "input-region-test");
    xdg_surface_set_window_geometry(xs, 10, 10, 180, 130);
    wl_surface_commit(surf);
    wait_for([] { return configured; });

    auto set_region = [&](const std::function<void(wl_region *)> &fill) {
        wl_region *r = wl_compositor_create_region(compositor);
        fill(r);
        wl_surface_set_input_region(surf, r);
        wl_region_destroy(r); // the surface keeps a copy
    };
    auto commit_buffer = [&] {
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_damage_buffer(surf, 0, 0, W, H);
        wl_surface_commit(surf);
    };

    // ---- 1. region set before the first buffer
    set_region([](wl_region *r) { wl_region_add(r, 10, 10, 90, 130); });
    commit_buffer();
    uint32_t id = 0;
    CHECK(wait_for([&] {
              id = v1.id_by_app.count("input-region-test") ? v1.id_by_app["input-region-test"] : 0;
              return id && v1.regions[id].count > 0;
          }),
          "step 1: viewer got no SURFACE_INPUT_REGION");
    {
        Region &r = v1.regions[id];
        CHECK(r.flags == 0 && r.rects.size() == 1 && r.rects[0].x == 0 && r.rects[0].y == 0 &&
                  r.rects[0].w == 90 && r.rects[0].h == 130,
              "step 1: region flags %u, %zu rects (first %d,%d %dx%d), want one 0,0 90x130",
              r.flags, r.rects.size(), r.rects.empty() ? 0 : r.rects[0].x,
              r.rects.empty() ? 0 : r.rects[0].y, r.rects.empty() ? 0 : r.rects[0].w,
              r.rects.empty() ? 0 : r.rects[0].h);
    }

    // ... in order: SURFACE_NEW, then the region, then the first FRAME
    wait_for([&] { return first_of(v1, XWM_MSG_FRAME) >= 0; });
    {
        int sn = first_of(v1, XWM_MSG_SURFACE_NEW), rg = first_of(v1, XWM_MSG_SURFACE_INPUT_REGION),
            fr = first_of(v1, XWM_MSG_FRAME);
        CHECK(sn >= 0 && rg > sn && fr > rg, "step 1: order NEW %d, REGION %d, FRAME %d", sn, rg,
              fr);
    }

    // ---- 2. a hole, committed with new content: the region comes first
    int    before = v1.regions[id].count;
    size_t mark   = v1.order.size();
    set_region([](wl_region *r) {
        wl_region_add(r, 0, 0, 200, 150);
        wl_region_subtract(r, 50, 50, 20, 20);
    });
    commit_buffer();
    CHECK(wait_for([&] {
              return v1.regions[id].count > before && first_of(v1, XWM_MSG_FRAME, mark) >= 0;
          }),
          "step 2: no region update and frame");
    CHECK(first_of(v1, XWM_MSG_SURFACE_INPUT_REGION, mark) < first_of(v1, XWM_MSG_FRAME, mark),
          "step 2: frame sent before its input region");
    {
        auto &rs = v1.regions[id].rects;
        bool  ok = v1.regions[id].flags == 0;
        for (int y = -2; ok && y < 133; ++y)
            for (int x = -2; ok && x < 183; ++x) {
                bool inside = x >= 0 && x < 180 && y >= 0 && y < 130;
                bool hole   = x >= 40 && x < 60 && y >= 40 && y < 60;
                ok          = covers(rs, x, y) == (inside && !hole);
                if (!ok) fprintf(stderr, "  step 2: point %d,%d wrong\n", x, y);
            }
        CHECK(ok, "step 2: region with a hole wrong in image coordinates");
    }

    // ---- 3. back to the whole surface
    before = v1.regions[id].count;
    wl_surface_set_input_region(surf, nullptr);
    wl_surface_commit(surf);
    CHECK(wait_for([&] { return v1.regions[id].count > before; }), "step 3: no region update");
    CHECK(v1.regions[id].flags == XWM_INPUT_REGION_ALL && v1.regions[id].rects.empty(),
          "step 3: flags %u, %zu rects, want ALL", v1.regions[id].flags,
          v1.regions[id].rects.size());

    // ---- 4. a late viewer gets the current region
    set_region([](wl_region *r) { wl_region_add(r, 0, 0, 50, 50); });
    wl_surface_commit(surf);
    wait_for([&] { return v1.regions[id].flags == 0; });
    Viewer v2;
    if (!viewer_connect(v2, argv[1])) return 1;
    viewers = {&v1, &v2};
    CHECK(wait_for([&] { return v2.regions[id].count > 0; }),
          "step 4: late viewer got no SURFACE_INPUT_REGION");
    {
        auto &rs = v2.regions[id].rects;
        CHECK(rs.size() == 1 && rs[0].x == 0 && rs[0].y == 0 && rs[0].w == 40 && rs[0].h == 40,
              "step 4: late viewer's region wrong (%zu rects)", rs.size());
        // ... after its SURFACE_NEW
        int new_at = -1, reg_at = -1;
        for (int i = 0; i < (int)v2.order.size(); ++i) {
            if (v2.order[i] == XWM_MSG_SURFACE_NEW && new_at < 0) new_at = i;
            if (v2.order[i] == XWM_MSG_SURFACE_INPUT_REGION && reg_at < 0) reg_at = i;
        }
        CHECK(new_at >= 0 && reg_at > new_at, "step 4: region not after SURFACE_NEW");
        wait_for([&] { return first_of(v2, XWM_MSG_FRAME) >= 0; });
        CHECK(reg_at < first_of(v2, XWM_MSG_FRAME),
              "step 4: late viewer's frame before its region");
    }

    // ---- 5. a commit that changes nothing sends nothing
    before = v1.regions[id].count;
    commit_buffer();
    wait_for([] { return false; }, 300);
    CHECK(v1.regions[id].count == before, "step 5: unchanged region sent again");

    // ---- 6. extreme coordinates; all of it outside the image
    before = v1.regions[id].count;
    set_region([](wl_region *r) {
        wl_region_add(r, INT32_MAX - 5, INT32_MAX - 5, INT32_MAX, INT32_MAX);
        wl_region_add(r, INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX);
        wl_region_subtract(r, INT32_MIN, 0, INT32_MAX, INT32_MAX);
    });
    wl_surface_commit(surf);
    CHECK(wait_for([&] { return v1.regions[id].count > before; }), "step 6: no region update");
    CHECK(v1.regions[id].flags == 0 && v1.regions[id].rects.empty(),
          "step 6: flags %u, %zu rects, want no input anywhere", v1.regions[id].flags,
          v1.regions[id].rects.size());
    CHECK(wl_display_roundtrip(dpy) >= 0, "step 6: app connection broken");

    // ---- 7. a scale-2 buffer whose cropped image isn't a whole number of
    // logical units (201 wide: crop 20,20 → 181x130 pixels): the viewer
    // shows it at scale 1, so the region is in buffer pixels.  Surface rect
    // (10,10) 50x50 is buffer (20,20) 100x100, image (0,0) 100x100.
    {
        const int OW = 201, OH = 150;
        size_t    osize = (size_t)OW * OH * 4;
        int       ofd   = memfd_create("test-input-region-odd", MFD_CLOEXEC);
        CHECK(ofd >= 0 && ftruncate(ofd, (off_t)osize) == 0, "step 7: buffer");
        wl_shm_pool *opool = wl_shm_create_pool(shm, ofd, (int32_t)osize);
        wl_buffer   *obuf =
            wl_shm_pool_create_buffer(opool, 0, OW, OH, OW * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(opool);
        close(ofd);
        before = v1.regions[id].count;
        set_region([](wl_region *r) { wl_region_add(r, 10, 10, 50, 50); });
        wl_surface_set_buffer_scale(surf, 2);
        wl_surface_attach(surf, obuf, 0, 0);
        wl_surface_damage_buffer(surf, 0, 0, OW, OH);
        wl_surface_commit(surf);
        CHECK(wait_for([&] { return v1.regions[id].count > before; }), "step 7: no region update");
        auto &rs = v1.regions[id].rects;
        CHECK(v1.regions[id].flags == 0 && rs.size() == 1 && rs[0].x == 0 && rs[0].y == 0 &&
                  rs[0].w == 100 && rs[0].h == 100,
              "step 7: %zu rects (first %d,%d %dx%d), want 0,0 100x100", rs.size(),
              rs.empty() ? 0 : rs[0].x, rs.empty() ? 0 : rs[0].y, rs.empty() ? 0 : rs[0].w,
              rs.empty() ? 0 : rs[0].h);
        wl_buffer_destroy(obuf);
    }

    xdg_toplevel_destroy(tl);
    xdg_surface_destroy(xs);
    wl_surface_destroy(surf);
    wl_buffer_destroy(buf);
    wl_display_roundtrip(dpy);
    wl_display_disconnect(dpy);
    close(v1.fd);
    close(v2.fd);

    if (failures) {
        fprintf(stderr, "test_input_region: FAIL (%d)\n", failures);
        return 1;
    }
    printf("test_input_region: OK\n");
    return 0;
}
