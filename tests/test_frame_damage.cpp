/*
 * test_frame_damage: end-to-end check of damage-rect FRAMEs.
 *
 * This process is a Wayland app and up to three viewers.  Each viewer applies
 * every FRAME it receives to a framebuffer with common/frame_codec.cpp (the
 * same code xw-view uses), and the result is compared with the app's buffer.
 *
 *  1. Full frame: a buffer with padded rows (stride > width*4) arrives intact.
 *  2. Small damage: a 20x10 change arrives as a rect update, not a full frame.
 *  3. A commit without a new buffer sends no FRAME.
 *  4. Stalled viewer: B stops reading while the app commits incompressible
 *     full frames and then 30 small changes.  When B drains, its image must
 *     equal the app's final buffer, in fewer frames than there were commits.
 *  5. Late viewer: C connects afterwards and gets the current image in full.
 *  6. Compression: the flat full frame in step 1 was sent compressed.
 *  7. Damage flood: >256 damage rects in one commit are sent as a full frame.
 *  8. Buffer scale 2: wl_surface.damage (surface coordinates) is scaled to
 *     buffer pixels, so a change covering the scaled area arrives intact.
 *  9. Stalled viewer + 300 scattered 1-pixel changes: its accumulated damage
 *     is bounded, and it still converges on the exact final image.
 * 10. Window geometry crop + damage at extreme int32 coordinates: the server
 *     must not overflow (UBSan is fatal in the test runs) and the cropped
 *     image must be right.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_frame_damage <viewer-socket-path>
 */
#include "../common/frame_codec.hpp"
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
#include <limits.h>
#include <map>
#include <vector>

static int failures = 0;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "test_frame_damage: FAIL line %d: ", __LINE__);                        \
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

// ---------------------------------------------------------------- viewer side
struct Viewer {
    int                                 fd = -1;
    std::vector<uint8_t>                in;
    std::map<uint32_t, xwm_framebuffer> fbs;
    uint32_t                            surface_id = 0; // last SURFACE_NEW
    int                                 frames     = 0;
    xwm_frame                           last{};       // header of the last FRAME
    size_t                              last_len = 0; // its payload length
    bool                                bad      = false;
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

// Read whatever is available (waiting up to timeout_ms for the first byte)
// and process complete messages.
static void viewer_pump(Viewer &v, int timeout_ms)
{
    pollfd p{v.fd, POLLIN, 0};
    if (poll(&p, 1, timeout_ms) <= 0) return;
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
        if (h.msg_type == XWM_MSG_SURFACE_NEW && h.payload_length >= sizeof(xwm_surface_new)) {
            xwm_surface_new sn;
            memcpy(&sn, pl, sizeof(sn));
            v.surface_id = sn.surface_id;
        } else if (h.msg_type == XWM_MSG_FRAME && h.payload_length >= sizeof(xwm_frame)) {
            memcpy(&v.last, pl, sizeof(xwm_frame));
            v.last_len      = h.payload_length;
            const char *err = nullptr;
            if (!xwm_apply_frame(v.fbs[v.last.surface_id], pl, h.payload_length, nullptr, &err)) {
                fprintf(stderr, "test_frame_damage: FRAME rejected: %s\n", err);
                v.bad = true;
            }
            v.frames++;
        }
        off += sizeof(h) + h.payload_length;
    }
    v.in.erase(v.in.begin(), v.in.begin() + (ptrdiff_t)off);
}

// Pump until no message arrives for quiet_ms.
static void viewer_settle(Viewer &v, int quiet_ms = 150)
{
    long until = now_ms() + quiet_ms;
    while (now_ms() < until) {
        int    before = v.frames;
        size_t pend   = v.in.size();
        viewer_pump(v, 20);
        if (v.frames != before || v.in.size() != pend) until = now_ms() + quiet_ms;
    }
}

// ------------------------------------------------------------------- app side
static wl_compositor *compositor;
static wl_shm        *shm;
static xdg_wm_base   *wm_base;
static bool           configured;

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

static const uint32_t W = 256, H = 200, STRIDE = W * 4 + 64; // padded rows

static uint32_t *row_ptr(uint8_t *px, uint32_t y) { return (uint32_t *)(px + (size_t)y * STRIDE); }

static void fill_rect(uint8_t *px, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t c)
{
    for (uint32_t y = y0; y < y0 + h; ++y)
        for (uint32_t x = x0; x < x0 + w; ++x) row_ptr(px, y)[x] = c;
}

static uint32_t rng = 99;
static void     fill_noise(uint8_t *px)
{
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            rng               = rng * 1103515245u + 12345u;
            row_ptr(px, y)[x] = 0xFF000000u | (rng >> 8);
        }
}

// The app's current image, tightly packed, as a viewer should see it.
static std::vector<uint8_t> tight(const uint8_t *px)
{
    std::vector<uint8_t> out((size_t)W * H * 4);
    for (uint32_t y = 0; y < H; ++y)
        memcpy(&out[(size_t)y * W * 4], px + (size_t)y * STRIDE, (size_t)W * 4);
    return out;
}

static bool matches(Viewer &v, const uint8_t *px)
{
    auto it = v.fbs.find(v.surface_id);
    return it != v.fbs.end() && it->second.width == W && it->second.height == H &&
           it->second.pixels == tight(px);
}

// As matches(), for a window geometry crop of (x0, y0, cw, ch).
static bool matches_crop(Viewer &v, const uint8_t *px, uint32_t x0, uint32_t y0, uint32_t cw,
                         uint32_t ch)
{
    auto it = v.fbs.find(v.surface_id);
    if (it == v.fbs.end() || it->second.width != cw || it->second.height != ch) return false;
    for (uint32_t y = 0; y < ch; ++y)
        if (memcmp(&it->second.pixels[(size_t)y * cw * 4],
                   px + (size_t)(y0 + y) * STRIDE + (size_t)x0 * 4, (size_t)cw * 4) != 0)
            return false;
    return true;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: test_frame_damage <viewer-sock>\n");
        return 2;
    }
    alarm(30);

    Viewer a, b;
    if (!viewer_connect(a, argv[1]) || !viewer_connect(b, argv[1])) {
        perror("test_frame_damage: connect");
        return 1;
    }
    int small = 4096;
    setsockopt(b.fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));

    wl_display *dpy = wl_display_connect(nullptr);
    if (!dpy) {
        fprintf(stderr, "test_frame_damage: wl_display_connect failed\n");
        return 1;
    }
    wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &reg_listener, nullptr);
    wl_display_roundtrip(dpy);
    if (!compositor || !shm || !wm_base) {
        fprintf(stderr, "test_frame_damage: missing globals\n");
        return 1;
    }
    wl_surface  *surf = wl_compositor_create_surface(compositor);
    xdg_surface *xs   = xdg_wm_base_get_xdg_surface(wm_base, surf);
    xdg_surface_add_listener(xs, &xs_listener, nullptr);
    xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
    xdg_toplevel_add_listener(tl, &tl_listener, nullptr);
    wl_surface_commit(surf);
    while (!configured && wl_display_roundtrip(dpy) >= 0) {}

    const size_t size = (size_t)STRIDE * H;
    int          mfd  = memfd_create("test-frame-damage", MFD_CLOEXEC);
    if (mfd < 0 || ftruncate(mfd, (off_t)size) < 0) return 1;
    auto *px = (uint8_t *)mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (px == MAP_FAILED) return 1;
    wl_shm_pool *pool = wl_shm_create_pool(shm, mfd, (int32_t)size);
    wl_buffer   *buf  = wl_shm_pool_create_buffer(pool, 0, W, H, STRIDE, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(mfd);

    auto commit = [&](int32_t x, int32_t y, int32_t w, int32_t h) {
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_damage_buffer(surf, x, y, w, h);
        wl_surface_commit(surf);
        wl_display_roundtrip(dpy); // server has processed the commit
    };

    // ---- 1. full frame with padded rows; 6. it was compressed
    fill_rect(px, 0, 0, W, H, 0xFF2040A0u);
    fill_rect(px, 10, 10, 50, 30, 0xFFFFFFFFu);
    memset(px + (size_t)W * 4, 0xAB,
           STRIDE - (size_t)W * 4); // garbage in the padding must not leak
    commit(0, 0, W, H);
    viewer_settle(a);
    CHECK(a.frames == 1, "step 1: expected 1 frame, got %d", a.frames);
    CHECK(matches(a, px), "step 1: full frame does not match the app's buffer");
    CHECK(a.last.num_rects == 0, "step 1: first frame should be full");
    printf("  full %ux%u frame: %zu bytes sent (%u raw)\n", W, H, a.last_len, W * H * 4);
    CHECK(a.last.encoding == XWM_ENC_ZLIB && a.last_len < W * H * 4 / 20,
          "step 6: flat full frame not compressed (encoding %u, %zu bytes)", a.last.encoding,
          a.last_len);

    // ---- 2. small damage arrives as a rect update
    fill_rect(px, 30, 40, 20, 10, 0xFFFF0000u);
    commit(30, 40, 20, 10);
    viewer_settle(a);
    CHECK(a.frames == 2, "step 2: expected 2 frames, got %d", a.frames);
    printf("  20x10 change: %zu bytes sent, %u rect(s)\n", a.last_len, a.last.num_rects);
    CHECK(a.last.num_rects >= 1, "step 2: small change sent as a full frame");
    CHECK(a.last_len < 20 * 10 * 4 + 256, "step 2: rect update is %zu bytes", a.last_len);
    CHECK(matches(a, px), "step 2: image wrong after rect update");

    // ---- 3. commit without a new buffer: no FRAME
    wl_surface_commit(surf);
    wl_display_roundtrip(dpy);
    viewer_settle(a, 200);
    CHECK(a.frames == 2, "step 3: commit without a buffer sent a frame (%d)", a.frames);

    // ---- 4. stalled viewer B: fill its socket, then many small changes
    // (B hasn't read anything yet; its socket fills with incompressible frames.)
    for (int i = 0; i < 4; ++i) {
        fill_noise(px);
        commit(0, 0, W, H);
    }
    const int commits = 30;
    for (int i = 0; i < commits; ++i) {
        uint32_t x = (uint32_t)(i * 7) % (W - 16), y = (uint32_t)(i * 5) % (H - 16);
        fill_rect(px, x, y, 16, 16, 0xFF000000u | (uint32_t)(i * 0x10203));
        commit((int32_t)x, (int32_t)y, 16, 16);
    }
    viewer_settle(a);
    CHECK(matches(a, px), "step 4: viewer A's image wrong after the burst");
    viewer_settle(b, 300);
    CHECK(matches(b, px), "step 4: stalled viewer B's final image wrong");
    CHECK(b.frames < 2 + 4 + commits,
          "step 4: stalled viewer got %d frames for %d commits (no merging)", b.frames,
          2 + 4 + commits);
    printf("  stalled viewer: %d frames for %d commits\n", b.frames, 2 + 4 + commits);

    // ---- 5. late viewer gets a correct full frame
    Viewer c;
    CHECK(viewer_connect(c, argv[1]), "step 5: connect failed");
    viewer_settle(c);
    CHECK(c.frames == 1 && c.last.num_rects == 0, "step 5: late viewer got %d frames", c.frames);
    CHECK(matches(c, px), "step 5: late viewer's image wrong");

    // ---- 7. damage flood: more than 256 rects in one commit
    {
        int before = a.frames;
        for (int i = 0; i < 300; ++i) {
            uint32_t x = (uint32_t)(i * 13) % W, y = (uint32_t)(i * 7) % H;
            fill_rect(px, x, y, 1, 1, 0xFF00FF00u + (uint32_t)i);
            wl_surface_damage_buffer(surf, (int32_t)x, (int32_t)y, 1, 1);
        }
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_commit(surf);
        wl_display_roundtrip(dpy);
        viewer_settle(a);
        CHECK(a.frames == before + 1, "step 7: expected one frame, got %d", a.frames - before);
        CHECK(a.last.num_rects == 0, "step 7: damage flood not sent as a full frame");
        CHECK(matches(a, px), "step 7: image wrong after damage flood");
    }

    // ---- 8. buffer scale 2: surface-coordinate damage covers 2x the pixels
    {
        wl_surface_set_buffer_scale(surf, 2);
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_damage_buffer(surf, 0, 0, W, H); // scale change: full refresh
        wl_surface_commit(surf);
        wl_display_roundtrip(dpy);
        fill_rect(px, 40, 60, 40, 30, 0xFF8040C0u); // buffer pixels 40..80 x 60..90
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_damage(surf, 20, 30, 20, 15); // the same area in surface coordinates
        wl_surface_commit(surf);
        wl_display_roundtrip(dpy);
        viewer_settle(a);
        CHECK(matches(a, px), "step 8: surface damage at buffer scale 2 left stale pixels");
        wl_surface_set_buffer_scale(surf, 1);
        commit(0, 0, W, H);
        viewer_settle(a);
    }

    // ---- 9. stalled viewer, many scattered single-pixel changes
    {
        viewer_settle(b);
        for (int i = 0; i < 4; ++i) { // fill B's socket again
            fill_noise(px);
            commit(0, 0, W, H);
        }
        for (int i = 0; i < 300; ++i) {
            uint32_t x = (uint32_t)(i * 37) % W, y = (uint32_t)(i * 11) % H;
            fill_rect(px, x, y, 1, 1, 0xFF0000FFu + (uint32_t)i);
            commit((int32_t)x, (int32_t)y, 1, 1);
        }
        viewer_settle(a);
        viewer_settle(b, 300);
        CHECK(matches(a, px), "step 9: viewer A's image wrong");
        CHECK(matches(b, px), "step 9: stalled viewer B's image wrong after scattered changes");
    }

    // ---- 10. cropped window geometry + extreme damage coordinates
    {
        const uint32_t gx = 10, gy = 8, gw = W - 20, gh = H - 16;
        xdg_surface_set_window_geometry(xs, gx, gy, gw, gh);
        commit(0, 0, W, H);
        fill_rect(px, 50, 50, 30, 20, 0xFFC0FFEEu);
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_damage_buffer(surf, INT_MIN + 5, INT_MIN + 5, INT_MAX, INT_MAX);
        wl_surface_damage_buffer(surf, INT_MAX - 5, INT_MAX - 5, INT_MAX, INT_MAX);
        wl_surface_damage(surf, INT_MIN, 0, INT_MAX, 1);
        wl_surface_damage_buffer(surf, 50, 50, 30, 20);
        wl_surface_commit(surf);
        wl_display_roundtrip(dpy);
        viewer_settle(a);
        CHECK(matches_crop(a, px, gx, gy, gw, gh), "step 10: cropped image wrong");
    }

    CHECK(!a.bad && !b.bad && !c.bad, "a viewer rejected a FRAME");

    munmap(px, size);
    wl_buffer_destroy(buf);
    xdg_toplevel_destroy(tl);
    xdg_surface_destroy(xs);
    wl_surface_destroy(surf);
    wl_display_roundtrip(dpy);
    wl_display_disconnect(dpy);
    close(a.fd);
    close(b.fd);
    close(c.fd);

    if (failures) {
        fprintf(stderr, "test_frame_damage: FAIL (%d checks)\n", failures);
        return 1;
    }
    printf("test_frame_damage: OK\n");
    return 0;
}
