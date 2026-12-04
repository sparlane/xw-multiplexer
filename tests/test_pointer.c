/*
 * test_pointer: tests pointer button input forwarding from viewer to Wayland client.
 *
 * Uses fork() to run two roles in a single binary:
 *
 *   Child  (Wayland client): creates a toplevel surface, binds wl_pointer,
 *          waits for a wl_pointer.button event, exits 0 on receipt.
 *
 *   Parent (viewer):         connects to the viewer socket after the child
 *          signals readiness via pipe, waits for SURFACE_NEW + FRAME, then
 *          sends XWM_MSG_INPUT_PTR (PTR_ENTER, then PTR_BUTTON).
 *          Exits with the child's exit code.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_pointer <viewer-socket-path>
 * Exits 0 if the button event reaches the Wayland client within 3 s.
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
#include <linux/input-event-codes.h>
#include <wayland-client.h>
#include "../xdg-shell-client.h"

/* ---- XWM wire protocol (subset) ---- */
typedef struct {
    uint32_t msg_type;
    uint32_t payload_length;
} xwm_msg_header;

#define XWM_MSG_SURFACE_NEW 0x10
#define XWM_MSG_FRAME 0x12
#define XWM_MSG_INPUT_PTR 0x21
#define XWM_MSG_ATTACH_ACK 0x30

#define XWM_PTR_ENTER 0
#define XWM_PTR_BUTTON 3

typedef struct __attribute__((packed)) {
    uint32_t surface_id;
    uint32_t time_ms;
    uint32_t event_type;
    int32_t  x;
    int32_t  y;
    uint32_t button;
    uint32_t button_state;
} xwm_input_ptr;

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
 * Child: Wayland client that waits for a wl_pointer.button event
 * ====================================================================== */

static struct wl_compositor *g_compositor = NULL;
static struct wl_shm        *g_shm        = NULL;
static struct xdg_wm_base   *g_wm_base    = NULL;
static struct wl_seat       *g_seat       = NULL;

static int g_configured      = 0;
static int g_frame_done      = 0;
static int g_button_received = 0;

/* Pipe write end — child writes a byte here when it has committed its first frame */
static int g_ready_pipe_wr = -1;

static int create_shm_fd(size_t size)
{
    int fd = memfd_create("xwm-pointer-test", MFD_CLOEXEC);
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

/* wl_pointer */
static void ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial, struct wl_surface *surf,
                      wl_fixed_t x, wl_fixed_t y)
{
    (void)data;
    (void)ptr;
    (void)serial;
    (void)surf;
    (void)x;
    (void)y;
}
static void ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial, struct wl_surface *surf)
{
    (void)data;
    (void)ptr;
    (void)serial;
    (void)surf;
}
static void ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time, wl_fixed_t x,
                       wl_fixed_t y)
{
    (void)data;
    (void)ptr;
    (void)time;
    (void)x;
    (void)y;
}
static void ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial, uint32_t time,
                       uint32_t button, uint32_t state)
{
    (void)data;
    (void)ptr;
    (void)serial;
    (void)time;
    (void)button;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) g_button_received = 1;
}
static void ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time, uint32_t axis,
                     wl_fixed_t value)
{
    (void)data;
    (void)ptr;
    (void)time;
    (void)axis;
    (void)value;
}
static void ptr_frame(void *data, struct wl_pointer *ptr)
{
    (void)data;
    (void)ptr;
}
static void ptr_axis_source(void *data, struct wl_pointer *ptr, uint32_t source)
{
    (void)data;
    (void)ptr;
    (void)source;
}
static void ptr_axis_stop(void *data, struct wl_pointer *ptr, uint32_t time, uint32_t axis)
{
    (void)data;
    (void)ptr;
    (void)time;
    (void)axis;
}
static void ptr_axis_discrete(void *data, struct wl_pointer *ptr, uint32_t axis, int32_t disc)
{
    (void)data;
    (void)ptr;
    (void)axis;
    (void)disc;
}

static const struct wl_pointer_listener ptr_listener = {
    .enter         = ptr_enter,
    .leave         = ptr_leave,
    .motion        = ptr_motion,
    .button        = ptr_button,
    .axis          = ptr_axis,
    .frame         = ptr_frame,
    .axis_source   = ptr_axis_source,
    .axis_stop     = ptr_axis_stop,
    .axis_discrete = ptr_axis_discrete,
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

    /* Bind pointer BEFORE creating the toplevel so pointer_resource is set
     * on the server when seat_send_pointer_enter() is called. */
    struct wl_pointer *ptr = wl_seat_get_pointer(g_seat);
    wl_pointer_add_listener(ptr, &ptr_listener, NULL);
    wl_display_roundtrip(display); /* server processes get_pointer */

    struct wl_surface  *surface  = wl_compositor_create_surface(g_compositor);
    struct xdg_surface *xdg_surf = xdg_wm_base_get_xdg_surface(g_wm_base, surface);
    xdg_surface_add_listener(xdg_surf, &xdg_surf_listener, NULL);
    struct xdg_toplevel *toplevel = xdg_surface_get_toplevel(xdg_surf);
    xdg_toplevel_add_listener(toplevel, &tl_listener, NULL);
    xdg_toplevel_set_title(toplevel, "xw-pointer-test");

    /* Initial commit — triggers configure */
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
    for (int i = 0; i < W * H; i++) px[i] = 0xFF00FF00u; /* solid green */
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

    /* Now wait up to 3 s for a pointer button event */
    {
        int wl_fd = wl_display_get_fd(display);
        int ms    = 3000;
        while (!g_button_received && ms > 0) {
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
    wl_pointer_release(ptr);
    wl_display_disconnect(display);

    if (!g_button_received) {
        fprintf(stderr, "child: button event never received\n");
        return 1;
    }
    return 0;
}

/* ======================================================================
 * Parent: viewer that sends INPUT_PTR (ENTER then BUTTON) after ready.
 * Returns the open viewer fd (caller must close it after waitpid).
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

    /* Send PTR_ENTER first — this makes us the primary viewer and causes
     * the server to call seat_send_pointer_enter() on the surface, which
     * sets up the pointer focus so the subsequent button event is delivered. */
    xwm_input_ptr enter_msg = {
        .surface_id   = surface_id,
        .time_ms      = 1000,
        .event_type   = XWM_PTR_ENTER,
        .x            = 0,
        .y            = 0,
        .button       = 0,
        .button_state = 0,
    };
    xwm_msg_header enter_hdr = {XWM_MSG_INPUT_PTR, (uint32_t)sizeof(enter_msg)};
    if (write(fd, &enter_hdr, sizeof(enter_hdr)) != (ssize_t)sizeof(enter_hdr) ||
        write(fd, &enter_msg, sizeof(enter_msg)) != (ssize_t)sizeof(enter_msg)) {
        fprintf(stderr, "parent: write PTR_ENTER failed\n");
        close(fd);
        return 1;
    }

    /* Give the server a moment to process PTR_ENTER and send enter to client */
    usleep(20000); /* 20 ms */

    /* Send PTR_BUTTON: BTN_LEFT pressed */
    xwm_input_ptr btn_msg = {
        .surface_id   = surface_id,
        .time_ms      = 1010,
        .event_type   = XWM_PTR_BUTTON,
        .x            = 0,
        .y            = 0,
        .button       = BTN_LEFT,
        .button_state = WL_POINTER_BUTTON_STATE_PRESSED,
    };
    xwm_msg_header btn_hdr = {XWM_MSG_INPUT_PTR, (uint32_t)sizeof(btn_msg)};
    if (write(fd, &btn_hdr, sizeof(btn_hdr)) != (ssize_t)sizeof(btn_hdr) ||
        write(fd, &btn_msg, sizeof(btn_msg)) != (ssize_t)sizeof(btn_msg)) {
        fprintf(stderr, "parent: write PTR_BUTTON failed\n");
        close(fd);
        return 1;
    }

    /* Keep viewer connection open — caller closes after waitpid() */
    *viewer_fd_out = fd;
    return 0;
}

/* ======================================================================
 * main
 * ====================================================================== */

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: WAYLAND_DISPLAY=<sock> test_pointer <viewer-socket>\n");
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
         * the server from seeing a hangup before it has processed INPUT_PTR. */
        int status = 0;
        waitpid(pid, &status, 0);
        if (viewer_fd >= 0) close(viewer_fd);

        int child_rc = WIFEXITED(status) ? WEXITSTATUS(status) : 1;

        if (parent_rc != 0 || child_rc != 0) {
            fprintf(stderr, "test_pointer: FAIL (parent=%d child=%d)\n", parent_rc, child_rc);
            return 1;
        }
        printf("test_pointer: OK\n");
        return 0;
    }
}
