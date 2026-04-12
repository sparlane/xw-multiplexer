#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

class ViewerConnection {
public:
    ViewerConnection() : fd_(-1), use_zlib_(false) {}
    ~ViewerConnection();

    bool connect_unix(const char *path);
    bool connect_tcp(const char *host, uint16_t port);
    int  fd() const { return fd_; }
    bool use_zlib() const { return use_zlib_; }
    bool send_raw(const void *buf, size_t len);
    bool recv_exact(void *buf, size_t len);

private:
    int  fd_;
    bool use_zlib_;
};
