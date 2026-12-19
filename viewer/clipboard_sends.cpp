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

void ClipboardSends::request(int server_fd, xwm_msg_type type, const char *mime, int fd)
{
    xwm_msg_type reply;
    switch (type) {
    case XWM_MSG_SEL_REQ:
        reply = XWM_MSG_SEL_DATA;
        break;
    case XWM_MSG_PSEL_REQ:
        reply = XWM_MSG_PSEL_DATA;
        break;
    case XWM_MSG_DND_DATA_REQ:
        reply = XWM_MSG_DND_DATA;
        break;
    default:
        close(fd);
        return;
    }
    xwm_sel_req req{};
    if (server_fd < 0 || sends.size() >= MAX_SENDS || strlen(mime) >= sizeof(req.mime)) {
        close(fd);
        return;
    }
    memcpy(req.mime, mime, strlen(mime) + 1);
    if (!xwm_send(server_fd, type, &req, sizeof(req))) {
        close(fd);
        return;
    }
    sends.emplace_back(this, reply, mime, fd);
}

void ClipboardSends::cancel(xwm_msg_type reply)
{
    sends.remove_if([reply](const Send &s) { return s.reply == reply; });
}

void ClipboardSends::deliver(xwm_msg_type reply, const std::vector<uint8_t> &payload)
{
    xwm_sel_data_hdr hdr;
    if (payload.size() < sizeof(hdr)) return;
    memcpy(&hdr, payload.data(), sizeof(hdr));
    hdr.mime[sizeof(hdr.mime) - 1] = '\0';
    auto it                        = std::find_if(sends.begin(), sends.end(), [&](const Send &s) {
        return !s.source && s.reply == reply && s.mime == hdr.mime;
    });
    if (it == sends.end()) return;

    size_t buffered = 0;
    for (const auto &s : sends) buffered += s.bytes.size();
    const size_t n = hdr.nbytes;
    if (!n || n > payload.size() - sizeof(hdr) || n > XWM_MAX_SEL_DATA_BYTES ||
        n > MAX_BUFFERED - buffered) {
        sends.erase(it);
        return;
    }

    int flags = fcntl(it->fd, F_GETFL);
    if (flags < 0 || fcntl(it->fd, F_SETFL, unsigned(flags) | unsigned(O_NONBLOCK)) < 0) {
        sends.erase(it);
        return;
    }
    const auto *bytes = payload.data() + sizeof(hdr);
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
