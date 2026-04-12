#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

class ViewerConnection {
public:
    ViewerConnection() : fd_(-1) {}
    ~ViewerConnection();

    bool connect_unix(const char *path);
    int  fd() const { return fd_; }
    bool send_raw(const void *buf, size_t len);

    // Read exactly len bytes; returns false on disconnect/error
    bool recv_exact(void *buf, size_t len);

private:
    int fd_;
};
