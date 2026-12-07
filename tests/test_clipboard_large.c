/*
 * test_clipboard_large: a large SEL_FETCHED payload that reaches the server
 * in many small writes is reassembled and delivered intact to the app.
 *
 * This process plays both roles:
 *   viewer — connects to the viewer socket, becomes primary (ATTACH_ACK),
 *            announces an incoming selection (SEL_INCOMING) byte-by-byte,
 *            waits for SEL_FETCH, then replies with a 1 MiB SEL_FETCHED
 *            message dribbled out in small chunks with pauses between them.
 *   app    — creates a toplevel (only the keyboard-focused client is offered
 *            the selection), binds wl_data_device, receives the offer,
 *            calls wl_data_offer.receive() and reads the pipe to EOF.
 *
 * The app does a wl_display roundtrip *before* draining its pipe: the server
 * must deliver into the pipe without blocking, or the roundtrip never
 * completes.  Finally the app asks again and the viewer disconnects without
 * answering: the app's pipe must reach EOF rather than stay open forever.
 *
 * Pass: the app reads exactly the bytes the viewer sent, and the abandoned
 * request ends in EOF.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_clipboard_large <viewer-socket-path>
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdint.h>
#include <wayland-client.h>
#include "../xdg-shell-client.h"

#define XWM_MSG_HELLO 0x01
#define XWM_MSG_ATTACH_ACK 0x30
#define XWM_MSG_SEL_INCOMING 0x54
#define XWM_MSG_SEL_FETCH 0x55
#define XWM_MSG_SEL_FETCHED 0x56

typedef struct __attribute__((packed)) {
    uint32_t msg_type;
    uint32_t payload_length;
} xwm_msg_header;
typedef struct __attribute__((packed)) {
    char     mime[128];
    uint32_t nbytes;
} xwm_sel_data_hdr;

#define MIME "text/plain;charset=utf-8"
#define DATA_BYTES (1024 * 1024 + 123)

static struct wl_seat                *seat;
static struct wl_data_device_manager *ddm;
static struct wl_compositor          *compositor;
static struct xdg_wm_base            *wm_base;
static struct wl_data_offer          *sel_offer;
static int                            offer_has_mime;

static void offer_offer(void *d, struct wl_data_offer *o, const char *mime)
{
    (void)d;
    (void)o;
    if (!strcmp(mime, MIME)) offer_has_mime = 1;
}
static void offer_source_actions(void *d, struct wl_data_offer *o, uint32_t a)
{
    (void)d;
    (void)o;
    (void)a;
}
static void offer_action(void *d, struct wl_data_offer *o, uint32_t a)
{
    (void)d;
    (void)o;
    (void)a;
}
static const struct wl_data_offer_listener offer_listener = {offer_offer, offer_source_actions,
                                                             offer_action};

static void dd_data_offer(void *d, struct wl_data_device *dd, struct wl_data_offer *o)
{
    (void)d;
    (void)dd;
    wl_data_offer_add_listener(o, &offer_listener, NULL);
}
static void dd_enter(void *d, struct wl_data_device *dd, uint32_t s, struct wl_surface *su,
                     wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *o)
{
    (void)d;
    (void)dd;
    (void)s;
    (void)su;
    (void)x;
    (void)y;
    (void)o;
}
static void dd_leave(void *d, struct wl_data_device *dd)
{
    (void)d;
    (void)dd;
}
static void dd_motion(void *d, struct wl_data_device *dd, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
    (void)d;
    (void)dd;
    (void)t;
    (void)x;
    (void)y;
}
static void dd_drop(void *d, struct wl_data_device *dd)
{
    (void)d;
    (void)dd;
}
static void dd_selection(void *d, struct wl_data_device *dd, struct wl_data_offer *o)
{
    (void)d;
    (void)dd;
    sel_offer = o;
}
static const struct wl_data_device_listener dd_listener = {dd_data_offer, dd_enter, dd_leave,
                                                           dd_motion,     dd_drop,  dd_selection};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface,
                       uint32_t ver)
{
    (void)d;
    (void)ver;
    if (!strcmp(iface, wl_seat_interface.name))
        seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
    else if (!strcmp(iface, wl_compositor_interface.name))
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name))
        wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
    else if (!strcmp(iface, wl_data_device_manager_interface.name))
        ddm = wl_registry_bind(r, name, &wl_data_device_manager_interface, 3);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n)
{
    (void)d;
    (void)r;
    (void)n;
}
static const struct wl_registry_listener reg_listener = {reg_global, reg_remove};

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Write buf in chunks of `chunk` bytes, sleeping between them so that the
 * server sees each chunk as a separate readable event. */
static int dribble(int fd, const uint8_t *buf, size_t len, size_t chunk, int sleep_us)
{
    while (len) {
        size_t n = len < chunk ? len : chunk;
        if (write_all(fd, buf, n) < 0) return -1;
        buf += n;
        len -= n;
        if (sleep_us) usleep(sleep_us);
    }
    return 0;
}

/* Read from the viewer socket until a message of type `want` is seen.
 * Returns 0 on success, -1 on timeout/disconnect. */
static int wait_for_msg(int fd, uint32_t want, int timeout_ms)
{
    static uint8_t acc[1 << 20];
    static size_t  acc_len;
    while (timeout_ms > 0) {
        while (acc_len >= sizeof(xwm_msg_header)) {
            xwm_msg_header h;
            memcpy(&h, acc, sizeof(h));
            size_t total = sizeof(h) + h.payload_length;
            if (total > sizeof(acc)) return -1;
            if (acc_len < total) break;
            memmove(acc, acc + total, acc_len - total);
            acc_len -= total;
            if (h.msg_type == want) return 0;
        }
        struct pollfd pfd = {fd, POLLIN, 0};
        if (poll(&pfd, 1, 20) > 0) {
            ssize_t n = read(fd, acc + acc_len, sizeof(acc) - acc_len);
            if (n <= 0) return -1;
            acc_len += (size_t)n;
        } else {
            timeout_ms -= 20;
        }
    }
    return -1;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: test_clipboard_large <viewer-sock>\n");
        return 1;
    }
    alarm(20);

    /* --- viewer side: connect, become primary --- */
    int                vfd  = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", argv[1]);
    if (vfd < 0 || connect(vfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("test_clipboard_large: connect viewer");
        return 1;
    }
    if (wait_for_msg(vfd, XWM_MSG_HELLO, 2000) < 0) {
        fprintf(stderr, "test_clipboard_large: FAIL no HELLO\n");
        return 1;
    }
    xwm_msg_header ack = {XWM_MSG_ATTACH_ACK, 0};
    /* Split even the 8-byte header across two writes. */
    if (dribble(vfd, (const uint8_t *)&ack, sizeof(ack), 3, 20000) < 0) return 1;

    /* --- app side: bind data device --- */
    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) {
        fprintf(stderr, "test_clipboard_large: FAIL wl_display_connect\n");
        return 1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &reg_listener, NULL);
    wl_display_roundtrip(dpy);
    if (!seat || !ddm || !compositor || !wm_base) {
        fprintf(stderr, "test_clipboard_large: FAIL missing globals\n");
        return 1;
    }
    /* A toplevel takes keyboard focus: only then is the app offered the
     * selection.  It needs no buffer. */
    struct wl_surface   *surf = wl_compositor_create_surface(compositor);
    struct xdg_surface  *xs   = xdg_wm_base_get_xdg_surface(wm_base, surf);
    struct xdg_toplevel *tl   = xdg_surface_get_toplevel(xs);
    (void)tl;
    struct wl_data_device *dd = wl_data_device_manager_get_data_device(ddm, seat);
    wl_data_device_add_listener(dd, &dd_listener, NULL);
    wl_display_roundtrip(dpy);

    /* --- viewer: announce incoming selection, one byte per write --- */
    uint8_t  inc[4 + sizeof(MIME)];
    uint32_t one = 1;
    memcpy(inc, &one, 4);
    memcpy(inc + 4, MIME, sizeof(MIME)); /* includes NUL */
    xwm_msg_header ih = {XWM_MSG_SEL_INCOMING, (uint32_t)sizeof(inc)};
    if (dribble(vfd, (const uint8_t *)&ih, sizeof(ih), 1, 1000) < 0) return 1;
    if (dribble(vfd, inc, sizeof(inc), 1, 1000) < 0) return 1;

    for (int i = 0; i < 100 && !(sel_offer && offer_has_mime); i++) wl_display_roundtrip(dpy);
    if (!sel_offer || !offer_has_mime) {
        fprintf(stderr, "test_clipboard_large: FAIL app never got selection offer\n");
        return 1;
    }

    /* --- app: request the data --- */
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0) {
        perror("pipe2");
        return 1;
    }
    wl_data_offer_receive(sel_offer, MIME, pfd[1]);
    wl_display_flush(dpy);
    close(pfd[1]);

    /* --- viewer: wait for SEL_FETCH, reply with a big payload in pieces --- */
    if (wait_for_msg(vfd, XWM_MSG_SEL_FETCH, 2000) < 0) {
        fprintf(stderr, "test_clipboard_large: FAIL no SEL_FETCH\n");
        return 1;
    }
    uint8_t *data = malloc(DATA_BYTES);
    for (size_t i = 0; i < DATA_BYTES; i++) data[i] = (uint8_t)(i * 31 + (i >> 9));

    xwm_sel_data_hdr dh;
    memset(&dh, 0, sizeof(dh));
    strncpy(dh.mime, MIME, sizeof(dh.mime) - 1);
    dh.nbytes         = DATA_BYTES;
    xwm_msg_header fh = {XWM_MSG_SEL_FETCHED, (uint32_t)(sizeof(dh) + DATA_BYTES)};
    if (dribble(vfd, (const uint8_t *)&fh, sizeof(fh), 5, 5000) < 0 ||
        dribble(vfd, (const uint8_t *)&dh, sizeof(dh), 50, 2000) < 0 ||
        dribble(vfd, data, 4000, 1000, 2000) < 0 || /* tiny pieces first */
        dribble(vfd, data + 4000, DATA_BYTES - 4000, 65536, 1000) < 0) {
        fprintf(stderr, "test_clipboard_large: FAIL writing SEL_FETCHED (server hung up?)\n");
        return 1;
    }

    /* --- app: talk to the server before reading the pipe.  A server that
     * writes the 1 MiB into the 64 KiB pipe synchronously is stuck until we
     * read, so this roundtrip would hang (alarm fires). --- */
    if (wl_display_roundtrip(dpy) < 0) {
        fprintf(stderr, "test_clipboard_large: FAIL roundtrip while paste pending\n");
        return 1;
    }

    /* --- app: read pipe to EOF and compare --- */
    uint8_t *got     = malloc(DATA_BYTES + 1);
    size_t   got_len = 0;
    for (;;) {
        ssize_t n = read(pfd[0], got + got_len, DATA_BYTES + 1 - got_len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got_len += (size_t)n;
        if (got_len > DATA_BYTES) break;
    }
    close(pfd[0]);

    int ok = got_len == DATA_BYTES && memcmp(got, data, DATA_BYTES) == 0;
    free(got);
    free(data);
    if (!ok) {
        fprintf(stderr, "test_clipboard_large: FAIL app read %zu bytes (expected %d)%s\n", got_len,
                DATA_BYTES, got_len == DATA_BYTES ? ", content mismatch" : "");
        return 1;
    }

    /* --- abandoned request: viewer hangs up instead of answering --- */
    if (pipe2(pfd, O_CLOEXEC) < 0) {
        perror("pipe2");
        return 1;
    }
    wl_data_offer_receive(sel_offer, MIME, pfd[1]);
    wl_display_flush(dpy);
    close(pfd[1]);
    if (wait_for_msg(vfd, XWM_MSG_SEL_FETCH, 2000) < 0) {
        fprintf(stderr, "test_clipboard_large: FAIL no second SEL_FETCH\n");
        return 1;
    }
    close(vfd);
    {
        struct pollfd p = {pfd[0], POLLIN, 0};
        char          c;
        if (poll(&p, 1, 2000) <= 0 || read(pfd[0], &c, 1) != 0) {
            fprintf(stderr, "test_clipboard_large: FAIL pipe not closed after viewer left\n");
            return 1;
        }
    }
    close(pfd[0]);

    wl_data_offer_destroy(sel_offer);
    wl_data_device_destroy(dd);
    wl_display_disconnect(dpy);

    printf("test_clipboard_large: OK (%d bytes)\n", DATA_BYTES);
    return 0;
}
