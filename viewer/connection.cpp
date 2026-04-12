#include "connection.hpp"
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>

ViewerConnection::~ViewerConnection()
{
    if (fd_ >= 0) close(fd_);
}

bool ViewerConnection::connect_tcp(const char *host, uint16_t port)
{
    struct addrinfo hints{}, *res;
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0) {
        fprintf(stderr, "connect_tcp: getaddrinfo failed\n");
        return false;
    }

    fd_ = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd_ < 0) { freeaddrinfo(res); perror("socket"); return false; }

    if (connect(fd_, res->ai_addr, res->ai_addrlen) < 0) {
        freeaddrinfo(res); perror("connect"); close(fd_); fd_ = -1; return false;
    }
    freeaddrinfo(res);

    int one = 1;
    setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    use_zlib_ = true;
    return true;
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
