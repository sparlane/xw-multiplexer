#pragma once
#include "../common/wire.hpp"
#include <glib.h>
#include <list>
#include <string>
#include <vector>

// Outgoing clipboard, primary selection and drag transfers on the viewer's
// GLib main context. Each send owns its pipe from request to EOF.
class ClipboardSends
{
  public:
    ClipboardSends()                                  = default;
    ClipboardSends(const ClipboardSends &)            = delete;
    ClipboardSends &operator=(const ClipboardSends &) = delete;

    // Takes ownership of fd even when the request cannot be sent.
    void request(int server_fd, xwm_msg_type request, const char *mime, int fd);
    void deliver(xwm_msg_type reply, const std::vector<uint8_t> &payload);
    void cancel(xwm_msg_type reply);

  private:
    struct Send {
        ClipboardSends      *owner;
        xwm_msg_type         reply;
        std::string          mime;
        int                  fd;
        guint                source = 0;
        std::vector<uint8_t> bytes;
        size_t               offset = 0;

        Send(ClipboardSends *queue, xwm_msg_type type, const char *name, int pipe_fd)
            : owner(queue), reply(type), mime(name), fd(pipe_fd)
        {
        }
        ~Send();
    };
    std::list<Send> sends; // stable GLib callback addresses, FIFO for same-MIME replies
    static gboolean writable(int fd, GIOCondition condition, gpointer data);
};
