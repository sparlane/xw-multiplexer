#include "connection.hpp"
#include <sys/socket.h>
#include <glib-unix.h>
#include <algorithm>
#include <sys/un.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

ViewerConnection::~ViewerConnection()
{
    if (watch_) g_source_remove(watch_);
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

void ViewerConnection::fail_output()
{
    failed_ = true;
    output_.clear();
    retained_ = offset_ = 0;
    // Wake the read watch and let the normal disconnect path end the loop.
    shutdown(fd_, SHUT_RDWR);
}

bool ViewerConnection::enqueue(xwm_msg_type type, const void *payload, uint32_t len)
{
    if (failed_ || fd_ < 0) return false;
    std::optional<uint32_t> motion;
    if (type == XWM_MSG_INPUT_PTR && len == sizeof(xwm_input_ptr)) {
        xwm_input_ptr ptr;
        memcpy(&ptr, payload, sizeof(ptr));
        if (ptr.event_type == XWM_PTR_MOTION) motion = uint32_t(ptr.surface_id);
    }
    // Never replace a partially sent message or cross an intervening event.
    if (motion && pending() && output_.back().motion_surface == motion &&
        (output_.size() > 1 || !offset_)) {
        memcpy(output_.back().bytes.data() + sizeof(xwm_msg_header), payload, len);
        return true;
    }

    constexpr size_t max_bytes    = size_t{64} * 1024 * 1024;
    constexpr size_t max_messages = 4096;
    if (output_.size() >= max_messages ||
        sizeof(xwm_msg_header) + uint64_t(len) > max_bytes - retained_) {
        fprintf(stderr, "xw-view: outgoing queue full, disconnecting\n");
        if (watch_) g_source_remove(watch_);
        watch_ = 0;
        fail_output();
        return false;
    }
    xwm_msg_header header{uint32_t(type), len};
    output_.push_back({std::vector<uint8_t>(sizeof(header) + len), motion});
    auto &bytes = output_.back().bytes;
    memcpy(bytes.data(), &header, sizeof(header));
    if (len) memcpy(bytes.data() + sizeof(header), payload, len);
    retained_ += bytes.size();
    if (!watch_) watch_ = g_unix_fd_add(fd_, G_IO_OUT, writable, this);
    return true;
}

gboolean ViewerConnection::writable(int fd, GIOCondition condition, gpointer data)
{
    auto &self = *static_cast<ViewerConnection *>(data);
    // Bound both bulk transfers and bursts of small input events per wakeup.
    size_t budget = size_t{256} * 1024;
    for (int i = 0; i < 128 && budget && self.pending(); ++i) {
        auto   &bytes = self.output_.front().bytes;
        size_t  n     = std::min(budget, bytes.size() - self.offset_);
        ssize_t sent  = send(fd, bytes.data() + self.offset_, n, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && condition == G_IO_OUT)
            return G_SOURCE_CONTINUE;
        if (sent <= 0) {
            self.fail_output();
            break;
        }
        self.offset_ += size_t(sent);
        budget -= size_t(sent);
        if (self.offset_ == bytes.size()) {
            self.retained_ -= bytes.size();
            self.output_.pop_front();
            self.offset_ = 0;
        }
    }
    if (self.pending()) return G_SOURCE_CONTINUE;
    self.watch_ = 0;
    return G_SOURCE_REMOVE;
}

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
