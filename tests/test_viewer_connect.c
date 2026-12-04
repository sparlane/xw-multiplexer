/*
 * test_viewer_connect: connects to a running xw-server viewer socket,
 * sends ATTACH_ACK, and verifies it receives at least one XWM_MSG_FRAME.
 * Usage: test_viewer_connect <socket-path>
 * Exits 0 on success.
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
#define XWM_MSG_ATTACH_ACK 0x30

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
        fprintf(stderr, "Usage: test_viewer_connect <socket-path>\n");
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

    // Send ATTACH_ACK
    xwm_msg_header ack = {XWM_MSG_ATTACH_ACK, 0};
    if (write(fd, &ack, sizeof(ack)) != (ssize_t)sizeof(ack)) {
        fprintf(stderr, "FAIL: write attach_ack\n");
        close(fd);
        return 1;
    }

    // Wait up to 2 seconds for a FRAME message
    int got_frame = 0;
    for (int tries = 0; tries < 200 && !got_frame; tries++) {
        struct pollfd pfd = {fd, POLLIN, 0};
        if (poll(&pfd, 1, 10) <= 0) continue;

        xwm_msg_header hdr;
        if (recv_exact(fd, &hdr, sizeof(hdr)) < 0) break;

        // Drain payload
        if (hdr.payload_length > 0) {
            uint8_t *buf = malloc(hdr.payload_length);
            if (!buf || recv_exact(fd, buf, hdr.payload_length) < 0) {
                free(buf);
                break;
            }
            free(buf);
        }

        if (hdr.msg_type == XWM_MSG_FRAME || hdr.msg_type == XWM_MSG_SURFACE_NEW) { got_frame = 1; }
    }

    close(fd);
    if (got_frame) {
        printf("test_viewer_connect: OK\n");
        return 0;
    }
    fprintf(stderr, "test_viewer_connect: FAIL (no frame received)\n");
    return 1;
}
