#pragma once
#include "connection.hpp"
#include "../common/clipboard_requests.hpp"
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

    ~ClipboardSends();
    void set_version(uint32_t agreed) { version = agreed; }

    // Takes ownership of fd even when the request cannot be sent.
    void request(ViewerConnection *conn, xwm_msg_type reply, const char *mime, int fd);
    void deliver(xwm_msg_type reply, const std::vector<uint8_t> &payload);
    void cancel(xwm_msg_type reply);

  private:
    struct Send {
        ClipboardSends      *owner;
        xwm_msg_type         reply;
        int                  fd;
        guint                source = 0;
        std::vector<uint8_t> bytes;
        size_t               offset = 0;

        Send(ClipboardSends *queue, xwm_msg_type type, int pipe_fd)
            : owner(queue), reply(type), fd(pipe_fd)
        {
        }
        ~Send();
    };
    uint32_t          version = XWM_PROTOCOL_MIN_VERSION;
    ViewerConnection *server  = nullptr;
    guint             timer   = 0;
    ClipboardRequests requests;
    std::list<Send>   sends; // stable GLib callback addresses
    void              send_request(xwm_msg_type reply, const xwm_sel_request &req);
    static gboolean   expire(gpointer data);
    static gboolean   writable(int fd, GIOCondition condition, gpointer data);
};
