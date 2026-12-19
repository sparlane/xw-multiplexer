#include "clipboard_sends.hpp"
#include <glib-unix.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>

// Bound descriptors (including requests awaiting a reply) and retained
// payloads across all three sources. Refuse excess transfers with EOF.
static constexpr size_t MAX_SENDS    = 64;
static constexpr size_t MAX_BUFFERED = size_t{64} * 1024 * 1024;

ClipboardSends::Send::~Send()
{
    if (source) g_source_remove(source);
    close(fd);
}

ClipboardSends::~ClipboardSends()
{
    if (timer) g_source_remove(timer);
}

gboolean ClipboardSends::expire(gpointer data)
{
    auto *self = static_cast<ClipboardSends *>(data);
    self->requests.expire();
    if (self->requests.waiting()) return G_SOURCE_CONTINUE;
    self->timer = 0;
    return G_SOURCE_REMOVE;
}

void ClipboardSends::send_request(xwm_msg_type reply, const xwm_sel_request &req)
{
    auto type = reply == XWM_MSG_SEL_DATA    ? XWM_MSG_SEL_REQ
                : reply == XWM_MSG_PSEL_DATA ? XWM_MSG_PSEL_REQ
                                             : XWM_MSG_DND_DATA_REQ;
    if (!xwm_send(server, type, &req, xwm_request_size(version))) requests.clear();
}

void ClipboardSends::request(int server_fd, xwm_msg_type reply, const char *mime, int fd)
{
    if (server_fd < 0 || requests.size() + sends.size() >= MAX_SENDS) {
        close(fd);
        return;
    }
    server = server_fd;
    if (!timer) timer = g_timeout_add(250, expire, this);
    xwm_sel_request req{};
    if (requests.add(version, reply, mime, fd, req)) send_request(reply, req);
}

void ClipboardSends::cancel(xwm_msg_type reply)
{
    requests.cancel(reply);
    sends.remove_if([reply](const Send &s) { return s.reply == reply; });
}

void ClipboardSends::deliver(xwm_msg_type reply, const std::vector<uint8_t> &payload)
{
    xwm_sel_reply hdr{};
    if (!xwm_read_reply(version, payload.data(), payload.size(), hdr)) return;
    bool next;
    int  fd = requests.take(reply, hdr, next);
    if (next) {
        xwm_sel_request req{};
        memcpy(req.mime, hdr.mime, sizeof(req.mime));
        send_request(reply, req);
    }
    if (fd < 0) return;

    size_t buffered = 0;
    for (const auto &s : sends) buffered += s.bytes.size();
    const size_t n = hdr.nbytes;
    if (!n || n > MAX_BUFFERED - buffered) {
        close(fd);
        return;
    }

    sends.emplace_back(this, reply, fd);
    auto it    = std::prev(sends.end());
    int  flags = fcntl(it->fd, F_GETFL);
    if (flags < 0 || fcntl(it->fd, F_SETFL, unsigned(flags) | unsigned(O_NONBLOCK)) < 0) {
        sends.erase(it);
        return;
    }
    const auto *bytes = payload.data() + xwm_reply_size(version);
    it->bytes.assign(bytes, bytes + n);
    it->source = g_unix_fd_add(it->fd, G_IO_OUT, writable, &*it);
    if (!it->source) sends.erase(it);
}

gboolean ClipboardSends::writable(int fd, GIOCondition condition, gpointer data)
{
    auto *s = static_cast<Send *>(data);
    // GLib reports ERR, HUP and NVAL even when watching only for OUT.
    if (condition == G_IO_OUT) {
        // One bounded write per dispatch so a fast reader also yields to
        // input and frames. A full pipe sleeps until GLib reports space.
        size_t  count = std::min<size_t>(size_t{64} * 1024, s->bytes.size() - s->offset);
        ssize_t n;
        do {
            n = write(fd, s->bytes.data() + s->offset, count);
        } while (n < 0 && errno == EINTR);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return G_SOURCE_CONTINUE;
        if (n > 0) {
            s->offset += (size_t)n;
            if (s->offset < s->bytes.size()) return G_SOURCE_CONTINUE;
        }
    }
    s->source = 0; // returning G_SOURCE_REMOVE drops this watch
    s->owner->sends.remove_if([fd](const Send &item) { return item.fd == fd; });
    return G_SOURCE_REMOVE;
}
