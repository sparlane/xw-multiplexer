/*
 * test_slow_viewer: a viewer that connects and never reads must not stall
 * the compositor.
 *
 *   1. Viewer A connects, shrinks its receive buffer, sends ATTACH_ACK and
 *      then never reads again.
 *   2. Viewer B connects and drains everything it is sent.
 *   3. This process also acts as a Wayland client: it maps a 256x256
 *      toplevel and commits a new buffer every time its frame callback fires.
 *
 * Each FRAME is ~256 KiB, larger than a Unix socket buffer, so a server that
 * writes to viewers with blocking I/O wedges on the first frame sent to A.
 *
 * Pass: within 3 s the client gets >= 20 frame callbacks and viewer B
 * receives >= 10 FRAME messages.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_slow_viewer <viewer-socket-path>
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdint.h>
#include <wayland-client.h>
#include "../xdg-shell-client.h"

#define XWM_MSG_FRAME 0x12
#define XWM_MSG_ATTACH_ACK 0x30

typedef struct {
    uint32_t msg_type;
    uint32_t payload_length;
} xwm_msg_header;

static struct wl_compositor *compositor;
static struct wl_shm        *shm;
static struct xdg_wm_base   *wm_base;
static int                   configured;
static int                   frame_pending;
static int                   frames_done;

static void wm_base_ping(void *d, struct xdg_wm_base *b, uint32_t s)
{
    (void)d;
    xdg_wm_base_pong(b, s);
}
static const struct xdg_wm_base_listener wm_base_listener = {.ping = wm_base_ping};

static void xdg_surface_configure(void *d, struct xdg_surface *s, uint32_t serial)
{
    (void)d;
    configured = 1;
    xdg_surface_ack_configure(s, serial);
}
static const struct xdg_surface_listener xdg_surface_listener = {.configure =
                                                                     xdg_surface_configure};

static void tl_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s)
{
    (void)d;
    (void)t;
    (void)w;
    (void)h;
    (void)s;
}
static void tl_close(void *d, struct xdg_toplevel *t)
{
    (void)d;
    (void)t;
}
static const struct xdg_toplevel_listener tl_listener = {.configure = tl_configure,
                                                         .close     = tl_close};

static void frame_done_cb(void *d, struct wl_callback *cb, uint32_t t)
{
    (void)d;
    (void)t;
    frames_done++;
    frame_pending = 0;
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = {.done = frame_done_cb};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface,
                       uint32_t ver)
{
    (void)d;
    if (!strcmp(iface, wl_compositor_interface.name))
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, ver < 5 ? ver : 5);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
    }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n)
{
    (void)d;
    (void)r;
    (void)n;
}
static const struct wl_registry_listener reg_listener = {reg_global, reg_remove};

static int connect_viewer(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    xwm_msg_header ack = {XWM_MSG_ATTACH_ACK, 0};
    if (write(fd, &ack, sizeof(ack)) != (ssize_t)sizeof(ack)) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Incremental parser for viewer B: counts complete, well-formed FRAME
 * messages (fixed header present, 256x256, pixel bytes match payload). */
typedef struct __attribute__((packed)) {
    uint32_t surface_id, width, height, format, encoding, num_rects, pixel_data_bytes, buffer_scale;
} xwm_frame;

#define FRAME_W 256
#define FRAME_H 256

static uint8_t  hdr_buf[8];
static size_t   hdr_got;
static uint32_t cur_type;
static uint32_t cur_len;
static size_t   body_left;
static uint8_t  fr_buf[sizeof(xwm_frame)];
static size_t   fr_got;
static int      viewer_frames;
static int      bad_frames;

static void finish_message(void)
{
    if (cur_type != XWM_MSG_FRAME) return;
    xwm_frame fr;
    if (fr_got < sizeof(fr)) {
        bad_frames++;
        return;
    }
    memcpy(&fr, fr_buf, sizeof(fr));
    if (fr.width == FRAME_W && fr.height == FRAME_H &&
        fr.pixel_data_bytes == cur_len - sizeof(fr) &&
        (fr.encoding != 0 || fr.pixel_data_bytes == FRAME_W * FRAME_H * 4))
        viewer_frames++;
    else
        bad_frames++;
}

static int drain_viewer(int fd)
{
    uint8_t buf[65536];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
        if (n == 0) return -1;
        size_t off = 0;
        while (off < (size_t)n) {
            if (body_left == 0 && hdr_got < 8) {
                size_t take = 8 - hdr_got;
                if (take > (size_t)n - off) take = (size_t)n - off;
                memcpy(hdr_buf + hdr_got, buf + off, take);
                hdr_got += take;
                off += take;
                if (hdr_got == 8) {
                    xwm_msg_header h;
                    memcpy(&h, hdr_buf, 8);
                    cur_type  = h.msg_type;
                    cur_len   = h.payload_length;
                    body_left = h.payload_length;
                    fr_got    = 0;
                    if (body_left == 0) {
                        finish_message();
                        hdr_got = 0;
                    }
                }
            } else {
                size_t take = body_left;
                if (take > (size_t)n - off) take = (size_t)n - off;
                if (fr_got < sizeof(fr_buf)) {
                    size_t f = sizeof(fr_buf) - fr_got;
                    if (f > take) f = take;
                    memcpy(fr_buf + fr_got, buf + off, f);
                    fr_got += f;
                }
                body_left -= take;
                off += take;
                if (body_left == 0) {
                    finish_message();
                    hdr_got = 0;
                }
            }
        }
    }
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: test_slow_viewer <viewer-sock>\n");
        return 1;
    }
    alarm(15); /* hard stop if the server wedges and we block in libwayland */

    int stalled = connect_viewer(argv[1]);
    if (stalled < 0) {
        perror("test_slow_viewer: connect stalled viewer");
        return 1;
    }
    int small = 4096;
    setsockopt(stalled, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));

    int good = connect_viewer(argv[1]);
    if (good < 0) {
        perror("test_slow_viewer: connect good viewer");
        return 1;
    }

    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) {
        fprintf(stderr, "test_slow_viewer: FAIL wl_display_connect\n");
        return 1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &reg_listener, NULL);
    wl_display_roundtrip(dpy);
    if (!compositor || !shm || !wm_base) {
        fprintf(stderr, "test_slow_viewer: FAIL missing globals\n");
        return 1;
    }

    struct wl_surface  *surf = wl_compositor_create_surface(compositor);
    struct xdg_surface *xs   = xdg_wm_base_get_xdg_surface(wm_base, surf);
    xdg_surface_add_listener(xs, &xdg_surface_listener, NULL);
    struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
    xdg_toplevel_add_listener(tl, &tl_listener, NULL);
    wl_surface_commit(surf);
    while (!configured && wl_display_roundtrip(dpy) >= 0) {}

    const int W = FRAME_W, H = FRAME_H, stride = W * 4;
    size_t    size = (size_t)stride * H;
    int       mfd  = memfd_create("xwm-slow-viewer", MFD_CLOEXEC);
    if (mfd < 0 || ftruncate(mfd, (off_t)size) < 0) {
        perror("memfd");
        return 1;
    }
    uint32_t *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (px == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, mfd, (int32_t)size);
    struct wl_buffer   *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(mfd);

    int      wl_fd    = wl_display_get_fd(dpy);
    long     deadline = now_ms() + 3000;
    uint32_t color    = 0xFF000000u;
    while (now_ms() < deadline && (frames_done < 20 || viewer_frames < 10)) {
        if (!frame_pending) {
            color += 0x010203u;
            for (int i = 0; i < W * H; i++) px[i] = color;
            struct wl_callback *cb = wl_surface_frame(surf);
            wl_callback_add_listener(cb, &frame_listener, NULL);
            wl_surface_attach(surf, buf, 0, 0);
            wl_surface_damage_buffer(surf, 0, 0, W, H);
            wl_surface_commit(surf);
            frame_pending = 1;
        }
        wl_display_flush(dpy);
        struct pollfd pfd[2] = {{wl_fd, POLLIN, 0}, {good, POLLIN, 0}};
        int           r      = poll(pfd, 2, 20);
        if (r < 0 && errno != EINTR) break;
        if (pfd[0].revents & POLLIN) {
            if (wl_display_dispatch(dpy) < 0) break;
        } else {
            wl_display_dispatch_pending(dpy);
        }
        if (pfd[1].revents & (POLLIN | POLLHUP)) {
            if (drain_viewer(good) < 0) {
                fprintf(stderr, "test_slow_viewer: good viewer disconnected\n");
                break;
            }
        }
    }

    munmap(px, size);
    close(stalled);
    close(good);
    wl_buffer_destroy(buf);
    xdg_toplevel_destroy(tl);
    xdg_surface_destroy(xs);
    wl_surface_destroy(surf);
    wl_display_disconnect(dpy);

    if (frames_done < 20 || viewer_frames < 10 || bad_frames) {
        fprintf(stderr,
                "test_slow_viewer: FAIL (frame callbacks=%d, good viewer frames=%d, "
                "malformed frames=%d)\n",
                frames_done, viewer_frames, bad_frames);
        return 1;
    }
    printf("test_slow_viewer: OK (frame callbacks=%d, good viewer frames=%d)\n", frames_done,
           viewer_frames);
    return 0;
}
