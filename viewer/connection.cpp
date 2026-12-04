#include "connection.hpp"
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

ViewerConnection::~ViewerConnection()
{
    if (fd_ >= 0) close(fd_);
}

bool ViewerConnection::connect_unix(const char *path)
{
    fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd_ < 0) {
        perror("socket");
        return false;
    }

    struct sockaddr_un addr {
    };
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

bool ViewerConnection::send_raw(const void *buf, size_t len) { return write_all(fd_, buf, len); }

bool ViewerConnection::read_available(size_t max_bytes)
{
    // Compact consumed bytes before growing the buffer.
    if (inoff_ > 0) {
        inbuf_.erase(inbuf_.begin(), inbuf_.begin() + (ptrdiff_t)inoff_);
        inoff_ = 0;
    }

    size_t total = 0;
    while (total < max_bytes) {
        size_t chunk = (size_t)256 * 1024;
        if (chunk > max_bytes - total) chunk = max_bytes - total;
        size_t old = inbuf_.size();
        inbuf_.resize(old + chunk);
        // MSG_DONTWAIT keeps reads non-blocking while writes (send_raw /
        // xwm_send) stay blocking on the same socket.
        ssize_t n = recv(fd_, inbuf_.data() + old, chunk, MSG_DONTWAIT);
        if (n < 0) {
            inbuf_.resize(old);
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
            return false;
        }
        inbuf_.resize(old + (size_t)n);
        if (n == 0) return false; // EOF
        total += (size_t)n;
    }
    return true;
}

int ViewerConnection::next_message(xwm_msg_header *hdr, std::vector<uint8_t> *payload,
                                   uint32_t max_payload)
{
    size_t avail = inbuf_.size() - inoff_;
    if (avail < sizeof(*hdr)) return 0;
    memcpy(hdr, inbuf_.data() + inoff_, sizeof(*hdr));
    if (hdr->payload_length > max_payload) return -1;
    if (avail < sizeof(*hdr) + hdr->payload_length) return 0;

    const uint8_t *p = inbuf_.data() + inoff_ + sizeof(*hdr);
    payload->assign(p, p + hdr->payload_length);
    inoff_ += sizeof(*hdr) + hdr->payload_length;

    // Release memory once a large message has been fully consumed.
    if (inoff_ == inbuf_.size()) {
        inoff_ = 0;
        if (inbuf_.capacity() > (size_t)4 * 1024 * 1024)
            std::vector<uint8_t>().swap(inbuf_);
        else
            inbuf_.clear();
    }
    return 1;
}
