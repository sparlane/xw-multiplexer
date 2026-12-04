/*
 * test_viewer_multi: opens two separate connections to the same viewer socket
 * and verifies that both connections receive an XWM_MSG_FRAME.
 * This tests that the server broadcasts frames to all attached viewers.
 *
 * Usage: test_viewer_multi <socket-path>
 * Exits 0 if both viewers receive a frame within 3 s.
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

static int connect_viewer(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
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

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: test_viewer_multi <socket-path>\n");
        return 1;
    }

    int fd1 = connect_viewer(argv[1]);
    if (fd1 < 0) {
        perror("connect viewer 1");
        return 1;
    }

    int fd2 = connect_viewer(argv[1]);
    if (fd2 < 0) {
        perror("connect viewer 2");
        close(fd1);
        return 1;
    }

    /* Poll both fds simultaneously until both have received a FRAME.
     * We drain messages round-robin using poll() on both fds together. */
    int got1 = 0, got2 = 0;
    int remaining_ms = 3000;

    while (remaining_ms > 0 && (!got1 || !got2)) {
        struct pollfd pfds[2] = {
            {fd1, POLLIN, 0},
            {fd2, POLLIN, 0},
        };
        /* Only watch fds that haven't gotten a frame yet */
        if (got1) pfds[0].fd = -1;
        if (got2) pfds[1].fd = -1;

        int r = poll(pfds, 2, 20);
        remaining_ms -= 20;
        if (r <= 0) continue;

        for (int i = 0; i < 2; i++) {
            if (pfds[i].revents & POLLIN) {
                int            fd = (i == 0) ? fd1 : fd2;
                xwm_msg_header hdr;
                if (recv_exact(fd, &hdr, sizeof(hdr)) < 0) goto done;

                if (hdr.payload_length > 0) {
                    uint8_t *buf = malloc(hdr.payload_length);
                    if (!buf) goto done;
                    int rc = recv_exact(fd, buf, hdr.payload_length);
                    free(buf);
                    if (rc < 0) goto done;
                }

                if (hdr.msg_type == XWM_MSG_FRAME) {
                    if (i == 0)
                        got1 = 1;
                    else
                        got2 = 1;
                }
            }
        }
    }

done:
    close(fd1);
    close(fd2);

    if (!got1 || !got2) {
        fprintf(stderr, "test_viewer_multi: FAIL (viewer1=%s viewer2=%s)\n",
                got1 ? "ok" : "no frame", got2 ? "ok" : "no frame");
        return 1;
    }

    printf("test_viewer_multi: OK\n");
    return 0;
}
