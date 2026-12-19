// A 4096-square raw image fills the payload limit before any headers.
#define TEST_NAME "test_frame_large"
#include "harness.hpp"
#include "../common/frame_codec.hpp"

static constexpr int side = 4096;

static bool receive(App &app, Viewer &viewer, Toplevel &small, xwm_framebuffer &fb,
                    const uint32_t *pixels, int height, bool legacy, uint32_t color)
{
    Msg  m;
    bool base = false, updated = false;
    int  row = 0;
    while (viewer_next(&viewer, &app, &m, 10000)) {
        if (m.type != XWM_MSG_FRAME) continue;
        if (m.data.size() > XWM_MAX_VIEWER_PAYLOAD) return false;
        const auto f = payload<xwm_frame>(m);
        if (f.width == 16) {
            xwm_framebuffer other;
            if (!xwm_apply_frame(other, m.data.data(), m.data.size(), nullptr)) return false;
            if (memcmp(other.pixels.data(), &color, sizeof(color)) == 0) updated = true;
            continue;
        }
        if (f.width != side || f.height != (uint32_t)height) return false;
        const char *error = nullptr;
        if (!xwm_apply_frame(fb, m.data.data(), m.data.size(), nullptr, &error)) {
            fprintf(stderr, "decode failed: %s\n", error);
            return false;
        }
        if (!f.num_rects) {
            if (!legacy || base || f.encoding != XWM_ENC_ZLIB) return false;
            base = true;
            continue;
        }
        if (base != legacy || f.num_rects != 1 ||
            f.encoding != (legacy ? XWM_ENC_RAW : (XWM_ENC_RAW | XWM_FRAME_BAND)))
            return false;
        xwm_rect r;
        memcpy(&r, m.data.data() + sizeof(f), sizeof(r));
        if (r.y != row || r.x || r.w != side) return false;
        if (!row) {
            // Force a second window to update while the socket is backlogged.
            wl_surface_attach(small.surf, make_buffer(&app, 16, 16, color), 0, 0);
            wl_surface_damage(small.surf, 0, 0, 16, 16);
            wl_surface_commit(small.surf);
            if (wl_display_roundtrip(app.dpy) < 0) return false;
        }
        row += r.h;
        if (row == height) {
            CHECK(updated, "second window starved during transfer");
            const size_t bytes = (size_t)side * height * 4;
            return fb.bands.empty() && fb.pixels.size() == bytes &&
                   memcmp(fb.pixels.data(), pixels, bytes) == 0;
        }
        if (!legacy && fb.bands.empty()) return false;
    }
    return false;
}

int main(int argc, char **argv)
{
    alarm(90);
    App      app;
    Toplevel large, small;
    if (argc != 2 || !app_open(&app) || !map_toplevel(&app, &large, 8, 8, "large") ||
        !map_toplevel(&app, &small, 16, 16, "small"))
        return 1;

    constexpr int size = side * (side + 1) * 4;
    int           fd   = memfd_create("noise", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) return 1;
    auto *pixels = (uint32_t *)mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) return 1;
    uint32_t x = 42;
    for (int i = 0; i < size / 4; ++i) {
        x ^= x << 13u;
        x ^= x >> 17u;
        x ^= x << 5u;
        pixels[i] = x;
    }
    wl_shm_pool *pool = wl_shm_create_pool(app.shm, fd, size);
    close(fd);
    Viewer          viewer;
    xwm_framebuffer fb;
    for (int h : {side, side + 1}) {
        auto *buf = wl_shm_pool_create_buffer(pool, 0, side, h, side * 4, WL_SHM_FORMAT_XRGB8888);
        wl_surface_attach(large.surf, buf, 0, 0);
        wl_surface_damage(large.surf, 0, 0, side, h);
        wl_surface_commit(large.surf);
        if (wl_display_roundtrip(app.dpy) < 0) return 1;
        if (h == side && !viewer_connect(&viewer, argv[1])) return 1;
        CHECK(receive(app, viewer, small, fb, pixels, h, false, 0xff000000u + (uint32_t)h),
              "incomplete image at height %d", h);
    }
    viewer_close(&viewer);
    for (uint32_t version : {XWM_FRAME_BANDS_VERSION, XWM_FRAME_BANDS_VERSION - 1}) {
        fb = {};
        if (!viewer_connect(&viewer, argv[1], version)) return 1;
        CHECK(receive(app, viewer, small, fb, pixels, side + 1, version < XWM_FRAME_BANDS_VERSION,
                      0xff112200u + version),
              "reattach at version %u", version);
        viewer_close(&viewer);
    }
    wl_shm_pool_destroy(pool);
    munmap(pixels, size);
    app_close(&app);
    return failures ? 1 : 0;
}
