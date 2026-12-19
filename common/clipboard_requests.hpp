#pragma once

#include "wire.hpp"
#include <chrono>
#include <list>
#include <vector>

// The responder has 10 seconds to read its source. Allow extra time for
// transport before the requester gives up and closes the destination.
static constexpr int XWM_SOURCE_TIMEOUT_MS  = 10000;
static constexpr int XWM_REQUEST_TIMEOUT_MS = 15000;

inline bool xwm_read_request(uint32_t version, const uint8_t *data, size_t size,
                             xwm_sel_request &req)
{
    if (size != xwm_request_size(version)) return false;
    req = {};
    memcpy(&req, data, size);
    return memchr(req.mime, 0, sizeof(req.mime)) && (version < XWM_CLIPBOARD_IDS || req.request_id);
}

inline bool xwm_read_reply(uint32_t version, const uint8_t *data, size_t size, xwm_sel_reply &hdr)
{
    const size_t prefix = xwm_reply_size(version);
    if (size < prefix) return false;
    hdr = {};
    memcpy(&hdr, data, prefix);
    return memchr(hdr.mime, 0, sizeof(hdr.mime)) && hdr.nbytes == size - prefix &&
           hdr.nbytes <= xwm_sel_limit(version) && (version < XWM_CLIPBOARD_IDS || hdr.request_id);
}

// One queue per connection, used by both ends of the protocol. Only the
// requester owns the destination pipe. The caller sends the returned wire
// request (if any) after the queue operation, since sending can disconnect.
class ClipboardRequests
{
  public:
    using Clock = std::chrono::steady_clock;

    ClipboardRequests()                                     = default;
    ClipboardRequests(const ClipboardRequests &)            = delete;
    ClipboardRequests &operator=(const ClipboardRequests &) = delete;
    ~ClipboardRequests() { clear(); }

    size_t size() const { return pending.size(); }

    // Takes ownership even if refused. False means queued or refused.
    bool add(uint32_t version, xwm_msg_type reply, const char *mime, int fd, xwm_sel_request &req)
    {
        req = {};
        if (pending.size() >= 64 || strlen(mime) >= sizeof(req.mime)) {
            close(fd);
            return false;
        }
        memcpy(req.mime, mime, strlen(mime) + 1);
        bool send = true;
        if (version >= XWM_CLIPBOARD_IDS) {
            req.request_id = next_id++;
        } else {
            for (const auto &p : pending)
                if (p.matches(reply, mime, 0)) send = false;
        }
        pending.push_back({reply, req, fd, send,
                           Clock::now() + std::chrono::milliseconds(XWM_REQUEST_TIMEOUT_MS)});
        return send;
    }

    // A matched descriptor passes to the writer. With a legacy peer,
    // release the next same-type request only after consuming this reply.
    int take(xwm_msg_type reply, const xwm_sel_reply &hdr, bool &send_next)
    {
        send_next = false;
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            if (!it->sent || !it->matches(reply, hdr.mime, hdr.request_id)) continue;
            int fd = it->fd;
            pending.erase(it);
            if (!hdr.request_id) {
                for (auto &p : pending) {
                    if (!p.matches(reply, hdr.mime, 0)) continue;
                    p.sent = send_next = true;
                    break;
                }
            }
            return fd;
        }
        return -1;
    }

    void clear()
    {
        for (auto &p : pending)
            if (p.fd >= 0) close(p.fd);
        pending.clear();
    }

    void cancel(xwm_msg_type reply)
    {
        discard([reply](const Pending &p) { return p.reply == reply; });
    }

    void expire(Clock::time_point now = Clock::now())
    {
        discard([now](const Pending &p) { return p.deadline <= now; });
    }

    bool waiting() const
    {
        for (const auto &p : pending)
            if (p.fd >= 0) return true;
        return false;
    }

  private:
    struct Pending {
        xwm_msg_type      reply;
        xwm_sel_request   req;
        int               fd;
        bool              sent;
        Clock::time_point deadline;
        bool              matches(xwm_msg_type type, const char *mime, uint64_t id) const
        {
            return reply == type && req.request_id == id && !strcmp(req.mime, mime);
        }
    };
    std::list<Pending> pending;
    uint64_t           next_id = 1;

    template <class Predicate> void discard(Predicate drop)
    {
        for (auto it = pending.begin(); it != pending.end();) {
            if (it->fd >= 0 && drop(*it)) {
                close(it->fd);
                it->fd = -1;
                // Without an ID, keep the slot for a late reply so it
                // can never reach a new reader after cancellation.
                if (!it->sent || it->req.request_id) {
                    it = pending.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }
};

// Both event loops read nonblocking source pipes. Never return partial data
// after an error or a transfer that exceeded the negotiated message limit.
inline bool xwm_source_done(int fd, std::vector<uint8_t> &bytes, uint32_t version)
{
    uint8_t buf[16384];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n == 0) return true;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
        if (n < 0 || bytes.size() + (size_t)n > xwm_sel_limit(version)) {
            bytes.clear();
            return true;
        }
        bytes.insert(bytes.end(), buf, buf + n);
    }
}
