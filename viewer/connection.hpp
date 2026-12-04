#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <vector>
#include "../common/wire.hpp"

class ViewerConnection {
public:
    ViewerConnection() : fd_(-1) {}
    ~ViewerConnection();

    bool connect_unix(const char *path);
    // Take ownership of an already-connected stream socket.
    void adopt_fd(int fd) { fd_ = fd; }
    int  fd() const { return fd_; }
    bool send_raw(const void *buf, size_t len);

    // Non-blocking receive.  read_available() appends whatever the socket
    // has ready (up to max_bytes) to an internal buffer and returns false on
    // EOF or error.  next_message() then pops one complete message, if any;
    // partial messages stay buffered until the rest arrives.
    bool read_available(size_t max_bytes);
    // Returns 1 if a message was produced, 0 if more data is needed, -1 if
    // the buffered header announces a payload larger than max_payload.
    int  next_message(xwm_msg_header *hdr, std::vector<uint8_t> *payload,
                      uint32_t max_payload);

private:
    int                  fd_;
    std::vector<uint8_t> inbuf_;
    size_t               inoff_ = 0; // parse offset into inbuf_
};
