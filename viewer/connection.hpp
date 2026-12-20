#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <vector>
#include <deque>
#include <optional>
#include <glib.h>
#include "../common/wire.hpp"

class ViewerConnection
{
  public:
    ViewerConnection() : fd_(-1) {}
    ViewerConnection(const ViewerConnection &)            = delete;
    ViewerConnection &operator=(const ViewerConnection &) = delete;
    ~ViewerConnection();

    bool connect_unix(const char *path);
    // Take ownership of an already-connected stream socket.
    void adopt_fd(int fd) { fd_ = fd; }
    int  fd() const { return fd_; }
    // Interactive sends are drained by the default GLib context. Overflow
    // terminates the connection so the server releases any held input.
    bool enqueue(xwm_msg_type type, const void *payload, uint32_t len);
    bool pending() const { return !output_.empty(); }

    // Non-blocking receive.  read_available() appends whatever the socket
    // has ready (up to max_bytes) to an internal buffer and returns false on
    // EOF or error.  next_message() then pops one complete message, if any;
    // partial messages stay buffered until the rest arrives.
    bool read_available(size_t max_bytes);
    // Returns 1 if a message was produced, 0 if more data is needed, -1 if
    // the buffered header announces a payload larger than max_payload.
    int next_message(xwm_msg_header *hdr, std::vector<uint8_t> *payload, uint32_t max_payload);

  private:
    struct Message {
        std::vector<uint8_t>    bytes;
        std::optional<uint32_t> motion_surface;
    };
    std::deque<Message> output_;
    size_t              retained_ = 0; // includes the sent prefix of the front message
    size_t              offset_   = 0;
    guint               watch_    = 0;
    bool                failed_   = false;
    void                fail_output();
    static gboolean     writable(int fd, GIOCondition condition, gpointer data);

    int                  fd_;
    std::vector<uint8_t> inbuf_;
    size_t               inoff_ = 0; // parse offset into inbuf_
};
