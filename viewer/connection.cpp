#include "connection.hpp"
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>

ViewerConnection::~ViewerConnection()
{
    if (fd_ >= 0) close(fd_);
}

bool ViewerConnection::connect_unix(const char *path)
{
    fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd_ < 0) { perror("socket"); return false; }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    if (connect(fd_, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(fd_);
        fd_ = -1;
        return false;
    }
    return true;
}

bool ViewerConnection::send_raw(const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd_, p + sent, len - sent);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

bool ViewerConnection::recv_exact(void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd_, p + got, len - got);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}
