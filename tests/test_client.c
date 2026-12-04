/*
 * Minimal Wayland test client for xw-server.
 * Creates a 64x64 surface, completes the xdg configure handshake,
 * commits a solid-color buffer, and waits for the frame callback.
 * Exits 0 on success, non-zero on failure.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <errno.h>
#include <wayland-client.h>
#include "../xdg-shell-client.h"

// ---- globals ----
static struct wl_compositor *compositor = NULL;
static struct wl_shm        *shm        = NULL;
static struct xdg_wm_base   *wm_base    = NULL;

static int      configured = 0;
static int      frame_done = 0;
static uint32_t ack_serial = 0;

// ---- helpers ----
static int create_shm_fd(size_t size)
{
    int fd = memfd_create("xwm-test-buf", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// ---- xdg_wm_base listener ----
static void wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

// ---- xdg_surface listener ----
static void xdg_surface_configure(void *data, struct xdg_surface *surf, uint32_t serial)
{
    (void)data;
    ack_serial = serial;
    configured = 1;
    xdg_surface_ack_configure(surf, serial);
}
static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

// ---- xdg_toplevel listener ----
static void toplevel_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                               struct wl_array *states)
{
    (void)data;
    (void)tl;
    (void)w;
    (void)h;
    (void)states;
}
static void toplevel_close(void *data, struct xdg_toplevel *tl)
{
    (void)data;
    (void)tl;
}
// Bound at xdg_wm_base v6: every event up to v6 needs a handler.
static void toplevel_configure_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h)
{
    (void)data;
    (void)tl;
    (void)w;
    (void)h;
}
static void toplevel_wm_capabilities(void *data, struct xdg_toplevel *tl, struct wl_array *caps)
{
    (void)data;
    (void)tl;
    (void)caps;
}
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure        = toplevel_configure,
    .close            = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities  = toplevel_wm_capabilities,
};

// ---- frame callback ----
static void frame_callback_done(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)data;
    (void)time;
    frame_done = 1;
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = {
    .done = frame_callback_done,
};

// ---- registry ----
static void registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface,
                            uint32_t version)
{
    (void)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        compositor =
            wl_registry_bind(reg, name, &wl_compositor_interface, version < 5 ? version : 5);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 6 ? version : 6);
        xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
    }
}
static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data;
    (void)reg;
    (void)name;
}
static const struct wl_registry_listener registry_listener = {
    .global        = registry_global,
    .global_remove = registry_global_remove,
};

// ---- main ----
int main(void)
{
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) {
        fprintf(stderr, "FAIL: wl_display_connect failed\n");
        return 1;
    }

    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);

    if (!compositor || !shm || !wm_base) {
        fprintf(stderr, "FAIL: missing globals compositor=%p shm=%p wm_base=%p\n",
                (void *)compositor, (void *)shm, (void *)wm_base);
        return 1;
    }

    struct wl_surface  *surface  = wl_compositor_create_surface(compositor);
    struct xdg_surface *xdg_surf = xdg_wm_base_get_xdg_surface(wm_base, surface);
    xdg_surface_add_listener(xdg_surf, &xdg_surface_listener, NULL);

    struct xdg_toplevel *toplevel = xdg_surface_get_toplevel(xdg_surf);
    xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);

    // Initial commit to trigger configure
    wl_surface_commit(surface);

    int tries = 0;
    while (!configured && tries++ < 100) wl_display_roundtrip(display);

    if (!configured) {
        fprintf(stderr, "FAIL: xdg_surface.configure never received\n");
        return 1;
    }

    // Create a 64x64 ARGB8888 shm buffer (solid blue)
    const int width = 64, height = 64, stride = width * 4;
    size_t    size = (size_t)stride * height;
    int       fd   = create_shm_fd(size);
    if (fd < 0) {
        fprintf(stderr, "FAIL: create_shm_fd: %s\n", strerror(errno));
        return 1;
    }
    uint32_t *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) {
        fprintf(stderr, "FAIL: mmap: %s\n", strerror(errno));
        close(fd);
        return 1;
    }
    for (int i = 0; i < width * height; i++) pixels[i] = 0xFF0000FFu; // solid blue
    munmap(pixels, size);

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    struct wl_buffer   *buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    // Register frame callback before commit
    struct wl_callback *frame_cb = wl_surface_frame(surface);
    wl_callback_add_listener(frame_cb, &frame_listener, NULL);

    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, width, height);
    wl_surface_commit(surface);
    wl_display_flush(display);

    // Use poll to wait for events — frame callback fires after 16ms (60Hz timer)
    {
        int wl_fd   = wl_display_get_fd(display);
        int ms_left = 2000;
        while (!frame_done && ms_left > 0) {
            wl_display_flush(display);
            struct pollfd pfd = {wl_fd, POLLIN, 0};
            int           r   = poll(&pfd, 1, 50);
            if (r > 0) wl_display_dispatch(display);
            ms_left -= 50;
        }
    }

    if (!frame_done) {
        fprintf(stderr, "FAIL: frame callback never fired\n");
        return 1;
    }

    printf("OK\n");

    wl_buffer_destroy(buffer);
    xdg_toplevel_destroy(toplevel);
    xdg_surface_destroy(xdg_surf);
    wl_surface_destroy(surface);
    xdg_wm_base_destroy(wm_base);
    wl_shm_destroy(shm);
    wl_compositor_destroy(compositor);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return 0;
}
