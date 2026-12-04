/*
 * test_input: tests keyboard input forwarding from viewer to Wayland client.
 *
 * Uses fork() to run two roles in a single binary:
 *
 *   Child  (Wayland client): creates a toplevel surface, binds wl_keyboard,
 *          waits for a wl_keyboard.key event, exits 0 on receipt.
 *
 *   Parent (viewer):         connects to the viewer socket after the child
 *          signals readiness via pipe, waits for SURFACE_NEW + FRAME, then
 *          sends XWM_MSG_INPUT_KEY.  Exits with the child's exit code.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_input <viewer-socket-path>
 * Exits 0 if the key event reaches the Wayland client within 3 s.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <stdint.h>
#include <wayland-client.h>
#include "../xdg-shell-client.h"

/* ---- XWM wire protocol (subset) ---- */
typedef struct {
    uint32_t msg_type;
    uint32_t payload_length;
} xwm_msg_header;

#define XWM_MSG_SURFACE_NEW 0x10
#define XWM_MSG_FRAME 0x12
#define XWM_MSG_INPUT_KEY 0x20
#define XWM_MSG_ATTACH_ACK 0x30

typedef struct __attribute__((packed)) {
    uint32_t surface_id;
    uint32_t time_ms;
    uint32_t key;
    uint32_t state;
    uint32_t mods_depressed;
    uint32_t mods_latched;
    uint32_t mods_locked;
    uint32_t group;
} xwm_input_key;

static int recv_exact(int fd, void *buf, size_t len)
{
    uint8_t *p   = buf;
    size_t   got = 0;
    while (got < len) {
        ssize_t n = read(fd, p + got, len - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

/* ======================================================================
 * Child: Wayland client that waits for a wl_keyboard.key event
 * ====================================================================== */

static struct wl_compositor *g_compositor = NULL;
static struct wl_shm        *g_shm        = NULL;
static struct xdg_wm_base   *g_wm_base    = NULL;
static struct wl_seat       *g_seat       = NULL;

static int g_configured   = 0;
static int g_frame_done   = 0;
static int g_key_received = 0;

/* Pipe write end — child writes a byte here when it has committed its first frame */
static int g_ready_pipe_wr = -1;

static int create_shm_fd(size_t size)
{
    int fd = memfd_create("xwm-input-test", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* xdg_wm_base */
static void wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};

/* xdg_surface */
static void xdg_surf_configure(void *data, struct xdg_surface *surf, uint32_t serial)
{
    (void)data;
    g_configured = 1;
    xdg_surface_ack_configure(surf, serial);
}
static const struct xdg_surface_listener xdg_surf_listener = {
    .configure = xdg_surf_configure,
};

/* xdg_toplevel */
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
static const struct xdg_toplevel_listener tl_listener = {
    .configure        = tl_configure,
    .close            = tl_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities  = toplevel_wm_capabilities,
};

/* Frame callback */
static void frame_done_cb(void *data, struct wl_callback *cb, uint32_t t)
{
    (void)data;
    (void)t;
    g_frame_done = 1;
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = {.done = frame_done_cb};

/* wl_keyboard */
static void kbd_keymap(void *data, struct wl_keyboard *kbd, uint32_t fmt, int32_t fd, uint32_t size)
{
    (void)data;
    (void)kbd;
    (void)fmt;
    (void)size;
    close(fd);
}
static void kbd_enter(void *data, struct wl_keyboard *kbd, uint32_t serial, struct wl_surface *surf,
                      struct wl_array *keys)
{
    (void)data;
    (void)kbd;
    (void)serial;
    (void)surf;
    (void)keys;
}
static void kbd_leave(void *data, struct wl_keyboard *kbd, uint32_t serial, struct wl_surface *surf)
{
    (void)data;
    (void)kbd;
    (void)serial;
    (void)surf;
}
static void kbd_key(void *data, struct wl_keyboard *kbd, uint32_t serial, uint32_t time,
                    uint32_t key, uint32_t state)
{
    (void)data;
    (void)kbd;
    (void)serial;
    (void)time;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        /* Accept any key press — parent sends KEY_A (30) */
        (void)key;
        g_key_received = 1;
    }
}
static void kbd_modifiers(void *data, struct wl_keyboard *kbd, uint32_t serial, uint32_t dep,
                          uint32_t lat, uint32_t lock, uint32_t grp)
{
    (void)data;
    (void)kbd;
    (void)serial;
    (void)dep;
    (void)lat;
    (void)lock;
    (void)grp;
}
static void kbd_repeat_info(void *data, struct wl_keyboard *kbd, int32_t rate, int32_t delay)
{
    (void)data;
    (void)kbd;
    (void)rate;
    (void)delay;
}
static const struct wl_keyboard_listener kbd_listener = {
    .keymap      = kbd_keymap,
    .enter       = kbd_enter,
    .leave       = kbd_leave,
    .key         = kbd_key,
    .modifiers   = kbd_modifiers,
    .repeat_info = kbd_repeat_info,
};

/* registry */
static void reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface,
                       uint32_t version)
{
    (void)data;
    if (!strcmp(iface, wl_compositor_interface.name))
        g_compositor =
            wl_registry_bind(reg, name, &wl_compositor_interface, version < 5 ? version : 5);
    else if (!strcmp(iface, wl_shm_interface.name))
        g_shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        g_wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 6 ? version : 6);
        xdg_wm_base_add_listener(g_wm_base, &wm_listener, NULL);
    } else if (!strcmp(iface, wl_seat_interface.name))
        g_seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 9 ? version : 9);
}
static void reg_global_remove(void *d, struct wl_registry *r, uint32_t n)
{
    (void)d;
    (void)r;
    (void)n;
}
static const struct wl_registry_listener reg_listener = {
    .global        = reg_global,
    .global_remove = reg_global_remove,
};

static int run_child(void)
{
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) {
        fprintf(stderr, "child: wl_display_connect failed\n");
        return 1;
    }

    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &reg_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);

    if (!g_compositor || !g_shm || !g_wm_base || !g_seat) {
        fprintf(stderr, "child: missing globals\n");
        return 1;
    }

    /* Bind keyboard BEFORE creating the toplevel so keyboard_resource is set
     * on the server when seat_set_keyboard_focus() is called. */
    struct wl_keyboard *kbd = wl_seat_get_keyboard(g_seat);
    wl_keyboard_add_listener(kbd, &kbd_listener, NULL);
    wl_display_roundtrip(display); /* server processes get_keyboard */

    struct wl_surface  *surface  = wl_compositor_create_surface(g_compositor);
    struct xdg_surface *xdg_surf = xdg_wm_base_get_xdg_surface(g_wm_base, surface);
    xdg_surface_add_listener(xdg_surf, &xdg_surf_listener, NULL);
    struct xdg_toplevel *toplevel = xdg_surface_get_toplevel(xdg_surf);
    xdg_toplevel_add_listener(toplevel, &tl_listener, NULL);
    xdg_toplevel_set_title(toplevel, "xw-input-test");

    /* Initial commit — triggers configure + keyboard enter on server */
    wl_surface_commit(surface);

    int tries = 0;
    while (!g_configured && tries++ < 100) wl_display_roundtrip(display);

    if (!g_configured) {
        fprintf(stderr, "child: configure never received\n");
        return 1;
    }

    /* Create and commit a buffer */
    const int W = 64, H = 64, stride = W * 4;
    size_t    sz  = (size_t)stride * H;
    int       bfd = create_shm_fd(sz);
    if (bfd < 0) {
        fprintf(stderr, "child: create_shm_fd failed\n");
        return 1;
    }

    uint32_t *px = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, bfd, 0);
    if (px == MAP_FAILED) {
        close(bfd);
        return 1;
    }
    for (int i = 0; i < W * H; i++) px[i] = 0xFF0000FFu;
    munmap(px, sz);

    struct wl_shm_pool *pool = wl_shm_create_pool(g_shm, bfd, (int32_t)sz);
    struct wl_buffer   *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(bfd);

    struct wl_callback *fcb = wl_surface_frame(surface);
    wl_callback_add_listener(fcb, &frame_listener, NULL);
    wl_surface_attach(surface, buf, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, W, H);
    wl_surface_commit(surface);
    wl_display_flush(display);

    /* Wait for frame callback */
    {
        int wl_fd = wl_display_get_fd(display);
        int ms    = 2000;
        while (!g_frame_done && ms > 0) {
            wl_display_flush(display);
            struct pollfd pfd = {wl_fd, POLLIN, 0};
            if (poll(&pfd, 1, 50) > 0) wl_display_dispatch(display);
            ms -= 50;
        }
    }
    if (!g_frame_done) {
        fprintf(stderr, "child: frame callback never fired\n");
        return 1;
    }

    /* Signal readiness to parent */
    uint8_t rdy = 1;
    (void)write(g_ready_pipe_wr, &rdy, 1);
    close(g_ready_pipe_wr);
    g_ready_pipe_wr = -1;

    /* Now wait up to 3 s for a keyboard key event */
    {
        int wl_fd = wl_display_get_fd(display);
        int ms    = 3000;
        while (!g_key_received && ms > 0) {
            wl_display_flush(display);
            struct pollfd pfd = {wl_fd, POLLIN, 0};
            if (poll(&pfd, 1, 50) > 0) wl_display_dispatch(display);
            ms -= 50;
        }
    }

    wl_buffer_destroy(buf);
    xdg_toplevel_destroy(toplevel);
    xdg_surface_destroy(xdg_surf);
    wl_surface_destroy(surface);
    wl_keyboard_release(kbd);
    wl_display_disconnect(display);

    if (!g_key_received) {
        fprintf(stderr, "child: key event never received\n");
        return 1;
    }
    return 0;
}

/* ======================================================================
 * Parent: viewer that sends INPUT_KEY after the child is ready.
 * Returns the open viewer fd (caller must close it after waitpid so the
 * connection stays alive until the server has delivered the key event).
 * ====================================================================== */

static int run_parent(const char *vsock_path, int ready_pipe_rd, int *viewer_fd_out)
{
    *viewer_fd_out = -1;

    /* Wait for child to signal it has committed its first frame */
    uint8_t rdy = 0;
    if (recv_exact(ready_pipe_rd, &rdy, 1) < 0) {
        fprintf(stderr, "parent: pipe read failed\n");
        close(ready_pipe_rd);
        return 1;
    }
    close(ready_pipe_rd);

    /* Give server a small moment to process the last roundtrip */
    usleep(50000); /* 50 ms */

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("parent: socket");
        return 1;
    }

    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", vsock_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("parent: connect");
        close(fd);
        return 1;
    }

    /* Send ATTACH_ACK — makes us primary viewer */
    xwm_msg_header ack = {XWM_MSG_ATTACH_ACK, 0};
    if (write(fd, &ack, sizeof(ack)) != (ssize_t)sizeof(ack)) {
        fprintf(stderr, "parent: write attach_ack failed\n");
        close(fd);
        return 1;
    }

    /* Wait for SURFACE_NEW + FRAME so we have a valid surface_id */
    uint32_t surface_id = 0;
    int      got_frame  = 0;
    for (int tries = 0; tries < 200 && !got_frame; tries++) {
        struct pollfd pfd = {fd, POLLIN, 0};
        if (poll(&pfd, 1, 10) <= 0) continue;

        xwm_msg_header hdr;
        if (recv_exact(fd, &hdr, sizeof(hdr)) < 0) break;

        if (hdr.payload_length > 0) {
            uint8_t *payload = malloc(hdr.payload_length);
            if (!payload) break;
            int rc = recv_exact(fd, payload, hdr.payload_length);
            if (rc == 0) {
                if (hdr.msg_type == XWM_MSG_SURFACE_NEW && hdr.payload_length >= 4)
                    memcpy(&surface_id, payload, 4);
                if (hdr.msg_type == XWM_MSG_FRAME) got_frame = 1;
            }
            free(payload);
            if (rc < 0) break;
        } else {
            if (hdr.msg_type == XWM_MSG_FRAME) got_frame = 1;
        }
    }

    if (!got_frame) {
        fprintf(stderr, "parent: never received FRAME from server\n");
        close(fd);
        return 1;
    }

    /* Send INPUT_KEY: KEY_A (keycode 30), pressed, no modifiers */
    xwm_input_key key_msg = {
        .surface_id     = surface_id,
        .time_ms        = 1000,
        .key            = 30, /* KEY_A */
        .state          = 1,  /* WL_KEYBOARD_KEY_STATE_PRESSED */
        .mods_depressed = 0,
        .mods_latched   = 0,
        .mods_locked    = 0,
        .group          = 0,
    };
    xwm_msg_header key_hdr = {XWM_MSG_INPUT_KEY, (uint32_t)sizeof(key_msg)};
    if (write(fd, &key_hdr, sizeof(key_hdr)) != (ssize_t)sizeof(key_hdr) ||
        write(fd, &key_msg, sizeof(key_msg)) != (ssize_t)sizeof(key_msg)) {
        fprintf(stderr, "parent: write INPUT_KEY failed\n");
        close(fd);
        return 1;
    }

    /* Keep the viewer connection open — caller closes it after waitpid() so
     * the server's hangup handler doesn't race against key-event delivery. */
    *viewer_fd_out = fd;
    return 0;
}

/* ======================================================================
 * main
 * ====================================================================== */

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: WAYLAND_DISPLAY=<sock> test_input <viewer-socket>\n");
        return 1;
    }

    int pipe_fds[2];
    if (pipe(pipe_fds) < 0) {
        perror("pipe");
        return 1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }

    if (pid == 0) {
        /* Child */
        close(pipe_fds[0]); /* close read end */
        g_ready_pipe_wr = pipe_fds[1];
        int rc          = run_child();
        exit(rc);
    } else {
        /* Parent */
        close(pipe_fds[1]); /* close write end */
        int viewer_fd = -1;
        int parent_rc = run_parent(argv[1], pipe_fds[0], &viewer_fd);

        /* Wait for child before closing the viewer connection — this prevents
         * the server from seeing a hangup before it has processed INPUT_KEY. */
        int status = 0;
        waitpid(pid, &status, 0);
        if (viewer_fd >= 0) close(viewer_fd);

        int child_rc = WIFEXITED(status) ? WEXITSTATUS(status) : 1;

        if (parent_rc != 0 || child_rc != 0) {
            fprintf(stderr, "test_input: FAIL (parent=%d child=%d)\n", parent_rc, child_rc);
            return 1;
        }
        printf("test_input: OK\n");
        return 0;
    }
}
