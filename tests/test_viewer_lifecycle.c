/*
 * test_viewer_lifecycle: connects to a running xw-server viewer socket and
 * verifies the full surface lifecycle message sequence:
 *   HELLO, SURFACE_NEW, SURFACE_TITLE, SURFACE_APP_ID, FRAME, SURFACE_DEL
 * (the title and app-id after SURFACE_NEW, though the app sets them first)
 *
 * Usage: test_viewer_lifecycle <socket-path>
 * Exits 0 if all six message types are received within 3 s.
 *
 * The check target runs test_titled_client (which sets title + app_id and
 * then exits) concurrently so that SURFACE_DEL arrives before the timeout.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/poll.h>
#include <stdint.h>

typedef struct {
    uint32_t msg_type;
    uint32_t payload_length;
} xwm_msg_header;

#define XWM_MSG_HELLO 0x01
#define XWM_MSG_SURFACE_NEW 0x10
#define XWM_MSG_SURFACE_DEL 0x11
#define XWM_MSG_FRAME 0x12
#define XWM_MSG_SURFACE_TITLE 0x14
#define XWM_MSG_SURFACE_APP_ID 0x1B
#define XWM_MSG_ATTACH_ACK 0x30

/* Bitmask of received message categories */
#define GOT_HELLO (1u << 0)
#define GOT_SURFACE_NEW (1u << 1)
#define GOT_TITLE (1u << 2)
#define GOT_APP_ID (1u << 3)
#define GOT_FRAME (1u << 4)
#define GOT_DEL (1u << 5)
#define GOT_ALL 0x3Fu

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

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: test_viewer_lifecycle <socket-path>\n");
        return 1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", argv[1]);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(fd);
        return 1;
    }

    /* Send ATTACH_ACK */
    xwm_msg_header ack = {XWM_MSG_ATTACH_ACK, 0};
    if (write(fd, &ack, sizeof(ack)) != (ssize_t)sizeof(ack)) {
        fprintf(stderr, "FAIL: write attach_ack\n");
        close(fd);
        return 1;
    }

    unsigned got = 0;
    /* 3 second timeout in 20 ms slices */
    for (int tries = 0; tries < 150 && got != GOT_ALL; tries++) {
        struct pollfd pfd = {fd, POLLIN, 0};
        if (poll(&pfd, 1, 20) <= 0) continue;

        xwm_msg_header hdr;
        if (recv_exact(fd, &hdr, sizeof(hdr)) < 0) {
            fprintf(stderr, "FAIL: recv header\n");
            break;
        }

        /* Drain payload */
        if (hdr.payload_length > 0) {
            uint8_t *buf = malloc(hdr.payload_length);
            if (!buf || recv_exact(fd, buf, hdr.payload_length) < 0) {
                free(buf);
                fprintf(stderr, "FAIL: recv payload\n");
                break;
            }
            free(buf);
        }

        switch (hdr.msg_type) {
        case XWM_MSG_HELLO:
            got |= GOT_HELLO;
            break;
        case XWM_MSG_SURFACE_NEW:
            got |= GOT_SURFACE_NEW;
            break;
        /* Only after SURFACE_NEW does a viewer know the surface (the app
         * sets them before its first commit) */
        case XWM_MSG_SURFACE_TITLE:
            if (got & GOT_SURFACE_NEW) got |= GOT_TITLE;
            break;
        case XWM_MSG_SURFACE_APP_ID:
            if (got & GOT_SURFACE_NEW) got |= GOT_APP_ID;
            break;
        case XWM_MSG_FRAME:
            got |= GOT_FRAME;
            break;
        case XWM_MSG_SURFACE_DEL:
            got |= GOT_DEL;
            break;
        default:
            break;
        }
    }

    close(fd);

    if (got != GOT_ALL) {
        fprintf(stderr, "test_viewer_lifecycle: FAIL (missing messages: %s%s%s%s%s%s)\n",
                (got & GOT_HELLO) ? "" : "HELLO ", (got & GOT_SURFACE_NEW) ? "" : "SURFACE_NEW ",
                (got & GOT_TITLE) ? "" : "SURFACE_TITLE ",
                (got & GOT_APP_ID) ? "" : "SURFACE_APP_ID ", (got & GOT_FRAME) ? "" : "FRAME ",
                (got & GOT_DEL) ? "" : "SURFACE_DEL");
        return 1;
    }

    printf("test_viewer_lifecycle: OK\n");
    return 0;
}
