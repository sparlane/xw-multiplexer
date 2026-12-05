#include "session.hpp"
#include "state.hpp"
#include "compositor.hpp"
#include "seat.hpp"
#include "xdg_shell.hpp"
#include "data_device.hpp"
#include "output.hpp"
#include "runner.hpp"
#include "../common/wire.hpp"
#include "../common/frame_codec.hpp"
#include "../xdg-shell-server.h"
#include <wayland-server.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <time.h>
#include <limits.h>
#include <stdint.h>

#include <vector>
#include <deque>
#include <map>
#include <unordered_map>
#include <memory>
#include <string>
#include <algorithm>
#include <iostream>
#include <thread>
#include <system_error>
#include <mutex>
#include <condition_variable>
#include <sys/eventfd.h>

// ---------------------------------------------------------------------------
// Limits
// ---------------------------------------------------------------------------

// Largest viewer→server payload we accept (clipboard data is the big one).
static constexpr uint32_t MAX_INBOUND_PAYLOAD = 16 * 1024 * 1024; // 16 MiB

// Cap on partially received inbound data summed over all viewers.  A viewer
// whose incomplete message pushes the total past this is disconnected.
static constexpr size_t MAX_INBOUND_TOTAL = (size_t)64 * 1024 * 1024; // 64 MiB

// Largest keymap a viewer may send (real ones are ~60 KiB).
static constexpr uint32_t MAX_KEYMAP_BYTES = 256 * 1024;
// Keymaps are compiled on the event loop (~1 ms for a real one, ~4 ms for a
// worst-case 256 KiB one): at most one compile per viewer per this interval;
// a burst is collapsed to its latest keymap, compiled when the interval ends.
static constexpr int KEYMAP_MIN_INTERVAL_MS = 100;

// SEL_INCOMING sanity limits.
static constexpr uint32_t MAX_SEL_MIMES       = 64;
static constexpr size_t   MAX_SEL_OFFER_BYTES = (size_t)64 * 1024;

// Default cap on bytes queued for a single viewer.  A viewer whose backlog
// exceeds this (with more than one message queued) is disconnected.
// Override with XWM_VIEWER_QUEUE_LIMIT=<bytes>.
static constexpr size_t DEFAULT_OUTBOUND_LIMIT = (size_t)128 * 1024 * 1024; // 128 MiB

// ---------------------------------------------------------------------------
// Per-viewer connection
//
// All viewer sockets are non-blocking.  Outbound messages go through a
// per-viewer queue drained on WL_EVENT_WRITABLE, so a slow viewer never
// blocks the compositor.  Inbound bytes are accumulated and only complete
// messages are dispatched.
//
// Frames are not encoded when a surface commits.  Each viewer accumulates the
// damage per surface and holds at most one placeholder queue entry per
// surface; the FRAME is encoded from the latest snapshot when that entry
// reaches the front of the queue.  A slow viewer therefore gets one update
// covering everything that changed since its last frame, never stale pixels
// and never lost damage.  CURSOR messages coalesce: an unsent one is replaced
// by a newer one.
// ---------------------------------------------------------------------------
struct xwm_session;

// A FRAME compressed on the worker thread (updates bigger than
// XWM_FRAME_COMPRESS_MAX): the worker owns a copy of the pixels, so the
// snapshot can change meanwhile.  Viewers whose queue is at this update
// wait for it; viewers needing the same update share the job.
struct frame_job {
    // Input, written before the job is queued
    uint32_t              surface_id = 0, w = 0, h = 0, fmt = 0, scale = 1;
    uint64_t              snapshot_gen = 0;
    std::vector<uint8_t>  pixels;
    std::vector<xwm_rect> rects;
    xwm_encode_options    opts;
    // Output, written by the worker before it hands the job back
    std::shared_ptr<std::vector<uint8_t>> msg; // header + payload; null if too big
    // Main thread only
    bool                  finished = false;
    std::vector<uint64_t> waiters; // viewer ids to flush when it's done
};

struct out_msg {
    std::shared_ptr<const std::vector<uint8_t>> buf;              // header + payload
    size_t                                      off          = 0; // bytes already written
    uint64_t                                    coalesce_key = 0; // 0 = never coalesce
    uint32_t frame_surface = 0;     // !buf: FRAME for this surface, encoded when at the front
    std::shared_ptr<frame_job> job; // !buf: being compressed; the queue waits for it
};

// What one viewer has of one surface.
struct viewer_surface {
    pixman_region32_t dirty;          // changed since the last FRAME was encoded
    bool              full   = true;  // next FRAME must be a full frame
    bool              queued = false; // a placeholder FRAME entry is in outq
    uint32_t          width = 0, height = 0, format = 0, scale = 0; // as last sent

    viewer_surface() { pixman_region32_init(&dirty); }
    ~viewer_surface() { pixman_region32_fini(&dirty); }
    viewer_surface(const viewer_surface &)            = delete;
    viewer_surface &operator=(const viewer_surface &) = delete;
};

struct viewer_conn {
    xwm_session            *sess       = nullptr;
    uint64_t                id         = 0; // stable id (fds get reused)
    int                     fd         = -1;
    bool                    dead       = false;
    bool                    is_primary = false; // owns input
    bool                    want_write = false; // WL_EVENT_WRITABLE armed
    struct wl_event_source *source     = nullptr;

    std::vector<uint8_t> inbuf; // partial inbound data
    std::deque<out_msg>  outq;
    size_t               out_bytes = 0; // unsent bytes of encoded messages in outq

    std::map<uint32_t, viewer_surface> surfaces; // by surface id

    // Where this viewer's pointer is (from its enter/motion/leave, tracked
    // even while it isn't primary), so a click that claims primary can
    // first enter the surface at the right spot: buttons carry no position.
    bool       ptr_inside  = false;
    uint32_t   ptr_surface = 0;
    wl_fixed_t ptr_x = 0, ptr_y = 0;

    // What this viewer reported about its real display; applied to the
    // session while it is the primary viewer.
    bool            has_output = false;
    xwm_output_info output;
    bool            has_keymap = false;
    std::string     keymap; // normalised (compiled and re-serialised)
    int32_t         repeat_rate  = 0;
    int32_t         repeat_delay = 0;

    // Keymap rate limiting (see KEYMAP_MIN_INTERVAL_MS)
    std::string             keymap_raw;     // last text received, as sent
    std::string             keymap_pending; // received while rate-limited
    int32_t                 pending_rate = 0, pending_delay = 0;
    bool                    has_pending_keymap     = false;
    long                    last_keymap_compile_ms = -100000;
    struct wl_event_source *keymap_timer           = nullptr;
};

// Last FRAME encoded for a surface, reused when another viewer needs exactly
// the same update (same snapshot, same rects).  Held weakly: the memory goes
// away as soon as no viewer queue still holds that frame.
struct frame_cache {
    uint64_t                                  snapshot_gen = 0;
    std::vector<xwm_rect>                     rects;
    std::weak_ptr<const std::vector<uint8_t>> buf;
};

// ---------------------------------------------------------------------------
// Async pipe read — used for sel/DnD data from app's wl_data_source.send event
// ---------------------------------------------------------------------------
struct pending_read {
    xwm_session            *sess;
    int                     read_fd;
    uint64_t                viewer_id; // viewer to respond to (0 = none)
    bool                    is_dnd;    // XWM_MSG_DND_DATA vs XWM_MSG_SEL_DATA
    char                    mime[128];
    std::vector<uint8_t>    data;
    struct wl_event_source *source;
};

static int on_pipe_readable(int /*fd*/, uint32_t mask, void *data);

// ---------------------------------------------------------------------------
// Session state (embedded into xwm_state via xwm_session pointer)
// ---------------------------------------------------------------------------
struct xwm_session {
    int                         listen_fd; // Unix domain socket
    char                        sock_path[108];
    struct wl_event_source     *accept_source;
    struct wl_event_source     *ping_timer;
    std::vector<viewer_conn *>  viewers; // heap-allocated: stable pointers
    uint64_t                    next_viewer_id = 1;
    size_t                      outbound_limit = DEFAULT_OUTBOUND_LIMIT;
    std::string                 name;
    xwm_state                  *state;
    uint32_t                    ping_serial;
    bool                        ping_pending;
    std::vector<pending_read *> pending_reads; // outstanding data-pipe reads

    xwm_encode_options                        frame_opts;
    std::unordered_map<uint32_t, frame_cache> frame_cache_by_surface;

    // Compression worker (null: disabled, big updates go raw)
    struct frame_worker                    *worker = nullptr;
    std::vector<std::shared_ptr<frame_job>> jobs_in_flight; // main thread
};

// One thread compressing big FRAMEs.  Finished jobs are handed back through
// `done` and an eventfd that wakes the event loop.
struct frame_worker {
    std::thread                            thread;
    std::mutex                             mu;
    std::condition_variable                cv;
    std::deque<std::shared_ptr<frame_job>> todo; // guarded by mu
    std::deque<std::shared_ptr<frame_job>> done; // guarded by mu
    bool                                   stop   = false;
    int                                    efd    = -1;
    struct wl_event_source                *source = nullptr;
};

// Forward declarations
static int  on_viewer_accept(int fd, uint32_t mask, void *data);
static int  on_viewer_event(int fd, uint32_t mask, void *data);
static int  on_ping_timer(void *data);
static void frame_worker_start(xwm_session *sess);
static void frame_worker_stop(xwm_session *sess);

// ---------------------------------------------------------------------------
// Viewer lookup helpers
// ---------------------------------------------------------------------------
static viewer_conn *primary_viewer(xwm_session *sess)
{
    for (auto *v : sess->viewers)
        if (!v->dead && v->is_primary) return v;
    return nullptr;
}

static viewer_conn *viewer_by_id(xwm_session *sess, uint64_t id)
{
    for (auto *v : sess->viewers)
        if (!v->dead && v->id == id) return v;
    return nullptr;
}

// ---------------------------------------------------------------------------
// The session's output and keymap follow the primary viewer.  Called whenever
// the primary viewer changes or reports something new.  A primary viewer that
// hasn't reported anything leaves the current settings alone.
// ---------------------------------------------------------------------------
static void apply_primary_env(xwm_session *sess)
{
    viewer_conn *v = primary_viewer(sess);
    if (!v) return;
    if (v->has_output && output_update(sess->state, v->output))
        xdg_shell_output_changed(sess->state);
    if (v->has_keymap) seat_set_keymap(sess->state, v->keymap, v->repeat_rate, v->repeat_delay);
}

static long monotonic_ms()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

// Compile and store a keymap a viewer sent (now, not rate-limited).
static void viewer_compile_keymap(viewer_conn *v, const std::string &raw, int32_t rate,
                                  int32_t delay)
{
    v->last_keymap_compile_ms = monotonic_ms();
    v->keymap_raw             = raw;
    // Validate now, so a bad keymap never replaces this viewer's last good one.
    std::string normalized = seat_normalize_keymap(raw.c_str());
    if (normalized.empty()) {
        fprintf(stderr, "session: VIEWER_KEYMAP from fd=%d does not compile, ignored\n", v->fd);
        return;
    }
    v->keymap       = std::move(normalized);
    v->repeat_rate  = rate;
    v->repeat_delay = delay;
    v->has_keymap   = true;
    if (v->is_primary) apply_primary_env(v->sess);
}

static int on_keymap_timer(void *data)
{
    auto *v = (viewer_conn *)data;
    if (v->dead || !v->has_pending_keymap) return 0;
    v->has_pending_keymap = false;
    std::string raw       = std::move(v->keymap_pending);
    v->keymap_pending.clear();
    viewer_compile_keymap(v, raw, v->pending_rate, v->pending_delay);
    return 0;
}

static void viewer_receive_keymap(viewer_conn *v, std::string raw, int32_t rate, int32_t delay)
{
    // Same text as last time (e.g. only the repeat settings changed): no compile.
    if (v->has_keymap && !v->has_pending_keymap && raw == v->keymap_raw) {
        v->repeat_rate  = rate;
        v->repeat_delay = delay;
        if (v->is_primary) apply_primary_env(v->sess);
        return;
    }
    long wait = v->last_keymap_compile_ms + KEYMAP_MIN_INTERVAL_MS - monotonic_ms();
    if (wait <= 0 && !v->has_pending_keymap) {
        viewer_compile_keymap(v, raw, rate, delay);
        return;
    }
    // Too soon: keep only the latest and compile it when the interval ends.
    v->keymap_pending     = std::move(raw);
    v->pending_rate       = rate;
    v->pending_delay      = delay;
    v->has_pending_keymap = true;
    if (!v->keymap_timer)
        v->keymap_timer = wl_event_loop_add_timer(
            wl_display_get_event_loop(v->sess->state->display), on_keymap_timer, v);
    if (v->keymap_timer) wl_event_source_timer_update(v->keymap_timer, (int)std::max(wait, 1L));
}

// ---------------------------------------------------------------------------
// Disconnect: closes the socket and frees buffers.  The viewer_conn object
// stays in sess->viewers (marked dead) until reap_dead_viewers() runs from a
// context where no callback can still hold a pointer to it.
// ---------------------------------------------------------------------------
static void viewer_disconnect(viewer_conn *v)
{
    if (v->dead) return;
    xwm_session *sess        = v->sess;
    bool         was_primary = v->is_primary;
    std::cout << "session: viewer disconnected fd=" << v->fd
              << (was_primary ? " (was primary)" : "") << std::endl;
    if (v->source) {
        wl_event_source_remove(v->source);
        v->source = nullptr;
    }
    close(v->fd);
    v->fd         = -1;
    v->dead       = true;
    v->is_primary = false;
    v->outq.clear();
    v->out_bytes = 0;
    v->surfaces.clear();
    if (v->keymap_timer) {
        wl_event_source_remove(v->keymap_timer);
        v->keymap_timer = nullptr;
    }
    std::vector<uint8_t>().swap(v->inbuf);

    // Apps waiting on clipboard data from this viewer get EOF.
    data_device_cancel_fetches_for_viewer(sess->state, v->id);

    // If this was the primary, promote the first surviving viewer
    if (was_primary) {
        for (auto *other : sess->viewers) {
            if (!other->dead) {
                other->is_primary = true;
                std::cout << "session: promoted fd=" << other->fd << " to primary\n";
                seat_release_all(sess->state);
                apply_primary_env(sess);
                xdg_shell_primary_changed(sess->state);
                break;
            }
        }
    }
}

static void reap_dead_viewers(xwm_session *sess)
{
    auto &vs = sess->viewers;
    vs.erase(std::remove_if(vs.begin(), vs.end(),
                            [](viewer_conn *v) {
                                if (!v->dead) return false;
                                delete v;
                                return true;
                            }),
             vs.end());
}

// ---------------------------------------------------------------------------
// Outbound queue
// ---------------------------------------------------------------------------
static void viewer_set_want_write(viewer_conn *v, bool want)
{
    if (v->want_write == want || !v->source) return;
    v->want_write = want;
    wl_event_source_fd_update(v->source, WL_EVENT_READABLE | (want ? WL_EVENT_WRITABLE : 0));
}

static std::shared_ptr<const std::vector<uint8_t>>
encode_frame_for_viewer(viewer_conn *v, uint32_t surface_id, std::shared_ptr<frame_job> *job);

// Write as much of the queue as the socket accepts without blocking.
static void viewer_flush(viewer_conn *v)
{
    while (!v->dead && !v->outq.empty()) {
        out_msg &m = v->outq.front();
        if (!m.buf) {
            // Placeholder FRAME: encode it now, from the latest snapshot (or
            // hand it to the worker and wait).
            if (!m.job) {
                auto buf = encode_frame_for_viewer(v, m.frame_surface, &m.job);
                if (!buf && !m.job) {
                    v->outq.pop_front(); // nothing left to send for that surface
                    continue;
                }
                m.buf = std::move(buf);
            }
            if (!m.buf) {
                if (!m.job->finished) {
                    // on_frame_worker_done flushes this viewer again.
                    viewer_set_want_write(v, false);
                    return;
                }
                std::shared_ptr<const std::vector<uint8_t>> done = m.job->msg;
                m.job.reset();
                if (!done) {
                    // Too big for the wire: dropped.  Its damage was taken
                    // from the viewer's dirty region, so the next frame for
                    // this surface must be a full one.
                    auto vs = v->surfaces.find(m.frame_surface);
                    if (vs != v->surfaces.end()) vs->second.full = true;
                    v->outq.pop_front();
                    continue;
                }
                m.buf = std::move(done);
            }
            v->out_bytes += m.buf->size();
            // Same rule as viewer_enqueue: one message may exceed the limit,
            // a backlog behind it may not.
            if (v->out_bytes > v->sess->outbound_limit && v->outq.size() > 1) {
                fprintf(stderr,
                        "session: viewer fd=%d backlog %zu bytes exceeds limit %zu, "
                        "disconnecting\n",
                        v->fd, v->out_bytes, v->sess->outbound_limit);
                viewer_disconnect(v);
                return;
            }
        }
        const uint8_t *p    = m.buf->data() + m.off;
        size_t         left = m.buf->size() - m.off;
        ssize_t        n    = send(v->fd, p, left, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                viewer_set_want_write(v, true);
                return;
            }
            fprintf(stderr, "session: write to viewer fd=%d failed: %s\n", v->fd, strerror(errno));
            viewer_disconnect(v);
            return;
        }
        m.off += (size_t)n;
        v->out_bytes -= (size_t)n;
        if (m.off == m.buf->size()) v->outq.pop_front();
    }
    if (!v->dead) viewer_set_want_write(v, false);
}

static std::shared_ptr<const std::vector<uint8_t>> build_msg(xwm_msg_type type, const void *payload,
                                                             uint32_t len)
{
    auto           buf = std::make_shared<std::vector<uint8_t>>(sizeof(xwm_msg_header) + len);
    xwm_msg_header hdr{(uint32_t)type, len};
    memcpy(buf->data(), &hdr, sizeof(hdr));
    if (len > 0) memcpy(buf->data() + sizeof(hdr), payload, len);
    return buf;
}

// Build a message whose payload is `head` followed by `tail` without an
// intermediate copy.
static std::shared_ptr<const std::vector<uint8_t>>
build_msg2(xwm_msg_type type, const void *head, size_t head_len, const void *tail, size_t tail_len)
{
    if (head_len > UINT32_MAX || tail_len > UINT32_MAX - head_len) {
        fprintf(stderr, "session: outbound message of %zu bytes exceeds wire limit, dropped\n",
                head_len + tail_len);
        return nullptr;
    }
    uint32_t       len = (uint32_t)(head_len + tail_len);
    auto           buf = std::make_shared<std::vector<uint8_t>>(sizeof(xwm_msg_header) + len);
    xwm_msg_header hdr{(uint32_t)type, len};
    memcpy(buf->data(), &hdr, sizeof(hdr));
    if (head_len) memcpy(buf->data() + sizeof(hdr), head, head_len);
    if (tail_len) memcpy(buf->data() + sizeof(hdr) + head_len, tail, tail_len);
    return buf;
}

static constexpr uint64_t CURSOR_KEY = (uint64_t)XWM_MSG_CURSOR << 32;

// Queue a pre-built message for a viewer and try to send it right away.
static void viewer_enqueue(viewer_conn *v, std::shared_ptr<const std::vector<uint8_t>> buf,
                           uint64_t coalesce_key = 0)
{
    if (v->dead || !buf) return;

    if (coalesce_key) {
        // Drop any older, not-yet-started message with the same key.  The
        // front entry may be partially written and must stay.
        for (size_t i = 0; i < v->outq.size(); ++i) {
            out_msg &m = v->outq[i];
            if (m.coalesce_key != coalesce_key || m.off != 0 || !m.buf) continue;
            v->out_bytes -= m.buf->size();
            v->outq.erase(v->outq.begin() + (ptrdiff_t)i);
            break; // invariant: at most one unstarted entry per key
        }
    }

    v->out_bytes += buf->size();
    v->outq.push_back({std::move(buf), 0, coalesce_key, 0});

    // A single message is always allowed, even one larger than the limit
    // (e.g. a full frame of a very large surface); the limit bounds backlog.
    // FRAMEs are encoded only at the front of the queue, so they add at most
    // one frame to the backlog.
    if (v->out_bytes > v->sess->outbound_limit && v->outq.size() > 1) {
        fprintf(stderr,
                "session: viewer fd=%d backlog %zu bytes exceeds limit %zu, "
                "disconnecting\n",
                v->fd, v->out_bytes, v->sess->outbound_limit);
        viewer_disconnect(v);
        return;
    }

    // If the socket is already known to be full, wait for WRITABLE.
    if (!v->want_write) viewer_flush(v);
}

static void viewer_send(viewer_conn *v, xwm_msg_type type, const void *payload, uint32_t len)
{
    viewer_enqueue(v, build_msg(type, payload, len));
}

static void broadcast(xwm_session *sess, const std::shared_ptr<const std::vector<uint8_t>> &buf,
                      uint64_t coalesce_key = 0)
{
    if (!buf) return;
    // Index loop: viewer_enqueue may disconnect (but never erases) viewers.
    for (size_t i = 0; i < sess->viewers.size(); ++i)
        if (!sess->viewers[i]->dead) viewer_enqueue(sess->viewers[i], buf, coalesce_key);
}

// ---------------------------------------------------------------------------
// Per-viewer frames
// ---------------------------------------------------------------------------

// More rects than this are sent as their bounding box instead.
static constexpr int MAX_FRAME_RECTS = 64;
// A viewer's accumulated damage for a surface is collapsed to its bounding
// box beyond this many rects, so a stalled viewer can't make each union
// slower and the region bigger without limit.
static constexpr int MAX_DIRTY_RECTS = 256;

static xwm_surface_data *find_surface(xwm_state *state, uint32_t id)
{
    xwm_surface_data *s;
    wl_list_for_each(s, &state->surfaces, link) if (s->id == id) return s;
    return nullptr;
}

// Record damage to `surface_id` for viewer v (nullptr = whole surface) and
// make sure a FRAME for it is queued.
static void viewer_mark_frame(viewer_conn *v, uint32_t surface_id, const pixman_region32_t *damage)
{
    if (v->dead) return;
    viewer_surface &vs = v->surfaces[surface_id];
    if (damage) {
        pixman_region32_union(&vs.dirty, &vs.dirty, damage);
        if (pixman_region32_n_rects(&vs.dirty) > MAX_DIRTY_RECTS) {
            pixman_box32_t ext = *pixman_region32_extents(&vs.dirty);
            pixman_region32_fini(&vs.dirty);
            pixman_region32_init_with_extents(&vs.dirty, &ext);
        }
    } else {
        vs.full = true;
    }
    if (vs.queued) return; // the queued entry will pick this damage up
    vs.queued = true;
    v->outq.push_back({nullptr, 0, 0, surface_id});
    if (!v->want_write) viewer_flush(v);
}

// The viewer is about to be told the surface is new (or gone): drop what it
// had queued for it, and start again from a full frame.
static void viewer_forget_surface(viewer_conn *v, uint32_t surface_id)
{
    for (auto it = v->outq.begin(); it != v->outq.end(); ++it) {
        if (!it->buf && it->frame_surface == surface_id) {
            v->outq.erase(it); // placeholders are never partially sent
            break;
        }
    }
    v->surfaces.erase(surface_id);
}

// Encode the FRAME `v` needs for `surface_id`.  Returns it, or null with
// *job set when it goes to the worker (or is already being compressed
// there), or null with no job when there's nothing to send.
static std::shared_ptr<const std::vector<uint8_t>>
encode_frame_for_viewer(viewer_conn *v, uint32_t surface_id, std::shared_ptr<frame_job> *job)
{
    auto vit = v->surfaces.find(surface_id);
    if (vit == v->surfaces.end()) return nullptr;
    viewer_surface &vs = vit->second;
    vs.queued          = false;

    xwm_surface_data *surf = find_surface(v->sess->state, surface_id);
    if (!surf || surf->snapshot.empty() || !surf->announced ||
        surf->role == XWM_SURFACE_ROLE_NONE || surf->role == XWM_SURFACE_ROLE_CURSOR) {
        pixman_region32_clear(&vs.dirty);
        return nullptr;
    }
    const uint32_t w   = (uint32_t)surf->snapshot_width;
    const uint32_t h   = (uint32_t)surf->snapshot_height;
    const uint32_t fmt = surf->snapshot_format;
    const uint32_t sc  = (uint32_t)surf->snapshot_scale;

    // Damage rects, unless this viewer needs (or would be better off with)
    // the whole surface.
    std::vector<xwm_rect> rects;
    bool full = vs.full || vs.width != w || vs.height != h || vs.format != fmt || vs.scale != sc;
    if (!full) {
        pixman_region32_intersect_rect(&vs.dirty, &vs.dirty, 0, 0, w, h);
        int                   n     = 0;
        const pixman_box32_t *boxes = pixman_region32_rectangles(&vs.dirty, &n);
        if (n == 0) return nullptr; // nothing changed since the last frame
        if (n > MAX_FRAME_RECTS) {
            boxes = pixman_region32_extents(&vs.dirty);
            n     = 1;
        }
        uint64_t area = 0;
        for (int i = 0; i < n; ++i) {
            const auto &b = boxes[i];
            rects.push_back(
                {(uint16_t)b.x1, (uint16_t)b.y1, (uint16_t)(b.x2 - b.x1), (uint16_t)(b.y2 - b.y1)});
            area += (uint64_t)(b.x2 - b.x1) * (uint64_t)(b.y2 - b.y1);
        }
        // Mostly-damaged: a full frame (no rects) is simpler and about as big.
        if (area * 4 >= (uint64_t)w * h * 3) rects.clear();
    }
    vs.full   = false;
    vs.width  = w;
    vs.height = h;
    vs.format = fmt;
    vs.scale  = sc;
    pixman_region32_clear(&vs.dirty);

    // Another viewer may already have needed exactly this update.
    frame_cache &cache = v->sess->frame_cache_by_surface[surface_id];
    if (cache.snapshot_gen == surf->snapshot_gen && cache.rects.size() == rects.size() &&
        (rects.empty() ||
         memcmp(cache.rects.data(), rects.data(), rects.size() * sizeof(xwm_rect)) == 0)) {
        if (auto shared = cache.buf.lock()) return shared;
    }

    // Too big to compress on the event loop: the worker does it.
    xwm_session *sess = v->sess;
    uint64_t     raw  = 0;
    if (rects.empty())
        raw = (uint64_t)w * h * 4;
    else
        for (const auto &r : rects) raw += (uint64_t)r.w * r.h * 4;
    if (sess->worker && sess->frame_opts.compress && raw > sess->frame_opts.compress_max_bytes) {
        for (const auto &j : sess->jobs_in_flight) {
            if (j->surface_id == surface_id && j->snapshot_gen == surf->snapshot_gen &&
                j->rects.size() == rects.size() &&
                (rects.empty() ||
                 memcmp(j->rects.data(), rects.data(), rects.size() * sizeof(xwm_rect)) == 0)) {
                j->waiters.push_back(v->id);
                *job = j;
                return nullptr;
            }
        }
        auto j                     = std::make_shared<frame_job>();
        j->surface_id              = surface_id;
        j->w                       = w;
        j->h                       = h;
        j->fmt                     = fmt;
        j->scale                   = sc;
        j->snapshot_gen            = surf->snapshot_gen;
        j->pixels                  = surf->snapshot; // a copy: the snapshot may change meanwhile
        j->rects                   = rects;
        j->opts                    = sess->frame_opts;
        j->opts.compress_max_bytes = SIZE_MAX;
        j->waiters.push_back(v->id);
        sess->jobs_in_flight.push_back(j);
        {
            std::lock_guard<std::mutex> lock(sess->worker->mu);
            sess->worker->todo.push_back(j);
        }
        sess->worker->cv.notify_one();
        *job = std::move(j);
        return nullptr;
    }

    auto msg = std::make_shared<std::vector<uint8_t>>();
    xwm_encode_frame(*msg, sizeof(xwm_msg_header), surface_id, w, h, fmt, sc, surf->snapshot.data(),
                     rects, v->sess->frame_opts);
    const size_t payload = msg->size() - sizeof(xwm_msg_header);
    if (payload > UINT32_MAX) {
        fprintf(stderr, "session: FRAME of %zu bytes exceeds wire limit, dropped\n", payload);
        vs.full = true;
        return nullptr;
    }
    xwm_msg_header hdr{(uint32_t)XWM_MSG_FRAME, (uint32_t)payload};
    memcpy(msg->data(), &hdr, sizeof(hdr));

    cache.snapshot_gen = surf->snapshot_gen;
    cache.rects        = std::move(rects);
    cache.buf          = msg;
    return msg;
}

// ---------------------------------------------------------------------------
// Async pipe-read callback (for outgoing clipboard / DnD data from the app)
// ---------------------------------------------------------------------------
static int on_pipe_readable(int /*fd*/, uint32_t mask, void *data)
{
    auto *pr = (pending_read *)data;

    if (mask & WL_EVENT_READABLE) {
        uint8_t buf[4096];
        ssize_t n;
        for (;;) {
            n = read(pr->read_fd, buf, sizeof(buf));
            if (n > 0) {
                pr->data.insert(pr->data.end(), buf, buf + (size_t)n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        // Not at EOF yet (EAGAIN): keep waiting for more data or the hangup.
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    }

    // Pipe closed by app (or error) — send whatever we read to the viewer
    wl_event_source_remove(pr->source);
    pr->source = nullptr;
    close(pr->read_fd);
    pr->read_fd = -1;

    if (viewer_conn *v = viewer_by_id(pr->sess, pr->viewer_id)) {
        xwm_sel_data_hdr hdr{};
        memcpy(hdr.mime, pr->mime, sizeof(hdr.mime));
        hdr.mime[sizeof(hdr.mime) - 1] = '\0';
        hdr.nbytes                     = (uint32_t)pr->data.size();

        auto msg_type = pr->is_dnd ? XWM_MSG_DND_DATA : XWM_MSG_SEL_DATA;
        viewer_enqueue(v,
                       build_msg2(msg_type, &hdr, sizeof(hdr), pr->data.data(), pr->data.size()));
    }

    // Remove from session's list
    auto &vec = pr->sess->pending_reads;
    vec.erase(std::remove(vec.begin(), vec.end(), pr), vec.end());
    delete pr;
    return 0;
}

// ---------------------------------------------------------------------------
// Start an async pipe read: send wl_data_source.send to the app and register
// the read end with the event loop.
// ---------------------------------------------------------------------------
static void begin_source_read(xwm_session *sess, struct wl_resource *source_res, const char *mime,
                              uint64_t viewer_id, bool is_dnd)
{
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) < 0) return;
    // Only the read end needs to be non-blocking; write end is for the app
    int flags = fcntl(pipefd[1], F_GETFL, 0);
    if (flags >= 0) fcntl(pipefd[1], F_SETFL, flags & ~O_NONBLOCK);

    wl_data_source_send_send(source_res, mime, pipefd[1]);
    close(pipefd[1]);

    auto *pr      = new pending_read{};
    pr->sess      = sess;
    pr->read_fd   = pipefd[0];
    pr->viewer_id = viewer_id;
    pr->is_dnd    = is_dnd;
    strncpy(pr->mime, mime, sizeof(pr->mime) - 1);
    pr->source = wl_event_loop_add_fd(wl_display_get_event_loop(sess->state->display), pipefd[0],
                                      WL_EVENT_READABLE | WL_EVENT_HANGUP, on_pipe_readable, pr);
    sess->pending_reads.push_back(pr);
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static void handle_surface_configure(xwm_state *state, const xwm_surface_configure *msg)
{
    xdg_shell_handle_surface_configure(state, msg);
}

static void send_hello(viewer_conn *v, const char *session_name)
{
    xwm_hello hello{};
    hello.version = XWM_PROTOCOL_VERSION;
    strncpy(hello.session_name, session_name, sizeof(hello.session_name) - 1);
    viewer_send(v, XWM_MSG_HELLO, &hello, sizeof(hello));
}

static std::vector<uint8_t> input_region_payload(const xwm_surface_data *surf)
{
    xwm_surface_input_region hdr{};
    hdr.surface_id = surf->id;
    hdr.flags      = surf->viewer_input_infinite ? XWM_INPUT_REGION_ALL : 0;
    hdr.num_rects  = surf->viewer_input_infinite ? 0 : (uint32_t)surf->viewer_input.size();
    std::vector<uint8_t> p(sizeof(hdr) + hdr.num_rects * sizeof(xwm_region_rect));
    memcpy(p.data(), &hdr, sizeof(hdr));
    if (hdr.num_rects)
        memcpy(p.data() + sizeof(hdr), surf->viewer_input.data(),
               hdr.num_rects * sizeof(xwm_region_rect));
    return p;
}

// Window-management requests go to the primary viewer only.
static void send_to_primary(xwm_session *sess, xwm_msg_type type, const void *payload, uint32_t len)
{
    if (viewer_conn *v = primary_viewer(sess)) viewer_send(v, type, payload, len);
}

static void send_surface_snapshot(viewer_conn *v, xwm_surface_data *surf)
{
    if (surf->snapshot.empty()) return;

    // Cursor surfaces are sent as XWM_MSG_CURSOR, not as regular surfaces
    if (surf->role == XWM_SURFACE_ROLE_CURSOR) {
        xwm_cursor hdr{};
        hdr.hotspot_x = surf->state->cursor_hotspot_x;
        hdr.hotspot_y = surf->state->cursor_hotspot_y;
        hdr.width     = (uint32_t)surf->snapshot_width;
        hdr.height    = (uint32_t)surf->snapshot_height;
        hdr.scale     = (uint32_t)std::max(surf->snapshot_scale, 1);
        viewer_enqueue(v,
                       build_msg2(XWM_MSG_CURSOR, &hdr, sizeof(hdr), surf->snapshot.data(),
                                  surf->snapshot.size()),
                       CURSOR_KEY);
        return;
    }

    // XWM_MSG_SURFACE_NEW with role info
    xwm_surface_new sn{};
    sn.surface_id = surf->id;
    sn.width      = (uint32_t)surf->snapshot_width;
    sn.height     = (uint32_t)surf->snapshot_height;
    sn.format     = surf->snapshot_format;
    sn.role       = surf->role;
    sn.parent_id  = surf->popup_parent;
    int32_t px, py;
    surface_popup_viewer_pos(v->sess->state, surf, &px, &py);
    sn.popup_x = px;
    sn.popup_y = py;
    viewer_forget_surface(v, surf->id);
    viewer_send(v, XWM_MSG_SURFACE_NEW, &sn, sizeof(sn));

    // XWM_MSG_SURFACE_TITLE if not empty
    if (!surf->title.empty()) {
        xwm_surface_title st{};
        st.surface_id = sn.surface_id;
        strncpy(st.title, surf->title.c_str(), sizeof(st.title) - 1);
        viewer_send(v, XWM_MSG_SURFACE_TITLE, &st, sizeof(st));
    }

    // XWM_MSG_SURFACE_APP_ID if not empty
    if (!surf->app_id.empty()) {
        xwm_surface_app_id sa{};
        sa.surface_id = sn.surface_id;
        strncpy(sa.app_id, surf->app_id.c_str(), sizeof(sa.app_id) - 1);
        viewer_send(v, XWM_MSG_SURFACE_APP_ID, &sa, sizeof(sa));
    }

    // Input region, unless it's the default (the whole surface); before the
    // frame, so its content is never shown with the default region
    if (surf->viewer_input_valid && !surf->viewer_input_infinite) {
        auto p = input_region_payload(surf);
        viewer_send(v, XWM_MSG_SURFACE_INPUT_REGION, p.data(), (uint32_t)p.size());
    }

    // XWM_MSG_FRAME (full)
    viewer_mark_frame(v, surf->id, nullptr);
}

// ---------------------------------------------------------------------------
// Ping timer — fires every 5s to send xdg_wm_base ping to connected clients
// ---------------------------------------------------------------------------
static int on_ping_timer(void *data)
{
    xwm_session *sess = (xwm_session *)data;

    // Send ping to every xdg_wm_base resource we know about
    // (In practice there's typically one client; iterate surfaces to find it)
    if (!sess->viewers.empty()) {
        // If a previous ping is still outstanding, just log a warning
        if (sess->ping_pending) { std::cout << "session: ping timeout warning (client slow)\n"; }
        // We don't have direct access to wm_base resources here;
        // ping is implemented in xdg_shell.cpp via the keepalive mechanism.
        // This timer serves as a hook for future enhancement.
    }
    wl_event_source_timer_update(sess->ping_timer, 5000);
    return 0;
}

// ---------------------------------------------------------------------------
// Accept callback
// ---------------------------------------------------------------------------
static void accept_viewer(xwm_session *sess, int client_fd)
{
    std::cout << "session: viewer connected fd=" << client_fd << std::endl;

    // Free viewers that disconnected since the last accept.  Safe here: no
    // viewer callback is on the stack.
    reap_dead_viewers(sess);

    if (sess->viewers.size() >= 32) {
        fprintf(stderr, "session: viewer limit (32) reached, rejecting fd=%d\n", client_fd);
        close(client_fd);
        return;
    }

    auto *v       = new viewer_conn{};
    v->sess       = sess;
    v->id         = sess->next_viewer_id++;
    v->fd         = client_fd;
    v->is_primary = (primary_viewer(sess) == nullptr);
    v->source     = wl_event_loop_add_fd(wl_display_get_event_loop(sess->state->display), client_fd,
                                         WL_EVENT_READABLE, on_viewer_event, v);
    if (!v->source) {
        fprintf(stderr, "session: failed to watch viewer fd=%d\n", client_fd);
        close(client_fd);
        delete v;
        return;
    }
    sess->viewers.push_back(v);

    send_hello(v, sess->name.c_str());

    // Send current state of all surfaces: announced windows and the cursor
    xwm_surface_data *surf;
    wl_list_for_each(surf, &sess->state->surfaces, link)
    {
        if (!surf->snapshot.empty() && (surf->announced || surf->role == XWM_SURFACE_ROLE_CURSOR))
            send_surface_snapshot(v, surf);
    }
}

static int on_viewer_accept(int /*fd*/, uint32_t /*mask*/, void *data)
{
    xwm_session *sess = (xwm_session *)data;

    for (;;) {
        int client_fd = accept4(sess->listen_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            break; // EAGAIN: backlog drained
        }
        accept_viewer(sess, client_fd);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// XWM_MSG_RUN: start a program in the session for a viewer
// ---------------------------------------------------------------------------
// Parse `argc` NUL-terminated strings filling `size` bytes exactly.
static bool parse_run_args(const uint8_t *p, size_t size, uint32_t argc,
                           std::vector<std::string> *out)
{
    if (argc < 1 || argc > XWM_RUN_MAX_ARGC) return false;
    size_t off = 0;
    for (uint32_t i = 0; i < argc; ++i) {
        const void *nul = memchr(p + off, '\0', size - off);
        if (!nul) return false;
        size_t len = (size_t)((const uint8_t *)nul - (p + off));
        out->emplace_back((const char *)p + off, len);
        off += len + 1;
    }
    return off == size && !(*out)[0].empty();
}

// Only a peer running as the server's user may start programs (the socket
// is 0700, but its directory may not be private).
static bool peer_is_us(int fd)
{
    struct ucred cred {
    };
    socklen_t len = sizeof(cred);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && len == sizeof(cred) &&
           cred.uid == geteuid();
}

static void handle_run(viewer_conn *v, const uint8_t *data, size_t size)
{
    xwm_run_result           res{};
    std::vector<std::string> argv;
    xwm_run                  req{};
    if (size >= sizeof(req)) memcpy(&req, data, sizeof(req));
    res.token = req.token;

    if (!v->sess->state->allow_run || !peer_is_us(v->fd)) {
        res.error = EPERM;
    } else if (size < sizeof(req) || size > XWM_RUN_MAX_BYTES ||
               !parse_run_args(data + sizeof(req), size - sizeof(req), req.argc, &argv)) {
        res.error = EINVAL;
    } else {
        pid_t pid = 0;
        res.error = runner_spawn(v->sess->name, argv, &pid);
        if (!res.error) res.pid = (int32_t)pid;
    }

    std::string what = argv.empty() ? std::string("(rejected)") : "'" + argv[0] + "'";
    std::cout << "session: fd=" << v->fd << " run " << what << ": "
              << (res.error ? strerror(res.error) : "pid " + std::to_string(res.pid)) << std::endl;
    viewer_send(v, XWM_MSG_RUN_RESULT, &res, sizeof(res));
}

// ---------------------------------------------------------------------------
// Inbound message dispatch (one complete message from a viewer)
// ---------------------------------------------------------------------------
static void handle_viewer_message(viewer_conn *v, const xwm_msg_header &hdr, const uint8_t *data,
                                  size_t size)
{
    xwm_session *sess = v->sess;
    const int    fd   = v->fd;

    // Whichever viewer sends input becomes the primary (last-active-wins).
    // This lets any attached viewer interact; only one viewer is primary at a time.
    auto claim_primary = [&]() {
        if (v->is_primary) return;
        std::cout << "session: fd=" << fd << " claimed primary\n";
        for (auto *other : sess->viewers) other->is_primary = false;
        v->is_primary = true;
        seat_release_all(sess->state);
        apply_primary_env(sess);
        xdg_shell_primary_changed(sess->state);
    };

    switch ((xwm_msg_type)hdr.msg_type) {
    case XWM_MSG_ATTACH_ACK:
        std::cout << "session: viewer ack fd=" << fd << std::endl;
        break;

    case XWM_MSG_RUN:
        handle_run(v, data, size);
        break;

    case XWM_MSG_VIEWER_OUTPUT: {
        if (size < sizeof(xwm_viewer_output)) break;
        xwm_viewer_output o;
        memcpy(&o, data, sizeof(o));
        if (o.width < 1 || o.height < 1 || o.width > 16384 || o.height > 16384 || o.scale < 1 ||
            o.scale > (int32_t)XWM_MAX_BUFFER_SCALE || o.refresh_mhz < 0 || o.phys_width_mm < 0 ||
            o.phys_height_mm < 0) {
            fprintf(stderr, "session: ignoring invalid VIEWER_OUTPUT from fd=%d\n", fd);
            break;
        }
        o.make[sizeof(o.make) - 1]   = '\0';
        o.model[sizeof(o.model) - 1] = '\0';
        v->output.width              = o.width;
        v->output.height             = o.height;
        v->output.refresh_mhz        = o.refresh_mhz;
        v->output.scale              = o.scale;
        v->output.phys_width_mm      = o.phys_width_mm;
        v->output.phys_height_mm     = o.phys_height_mm;
        v->output.make               = o.make[0] ? o.make : "xwm";
        v->output.model              = o.model[0] ? o.model : "virtual";
        v->has_output                = true;
        if (v->is_primary) apply_primary_env(sess);
        break;
    }

    case XWM_MSG_VIEWER_KEYMAP: {
        if (size < sizeof(xwm_viewer_keymap)) break;
        xwm_viewer_keymap kh;
        memcpy(&kh, data, sizeof(kh));
        if (kh.format == WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP) {
            // The viewer's keyboard lost its keymap: forget ours for it.
            v->has_keymap         = false;
            v->has_pending_keymap = false;
            v->keymap_raw.clear();
            if (v->is_primary)
                seat_set_keymap(sess->state, sess->state->default_keymap, kh.repeat_rate,
                                kh.repeat_delay);
            break;
        }
        const char *text  = (const char *)(data + sizeof(kh));
        size_t      avail = size - sizeof(kh);
        if (kh.format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || kh.keymap_size == 0 ||
            kh.keymap_size > avail || kh.keymap_size > MAX_KEYMAP_BYTES ||
            text[kh.keymap_size - 1] != '\0') {
            fprintf(stderr, "session: ignoring invalid VIEWER_KEYMAP from fd=%d\n", fd);
            break;
        }
        viewer_receive_keymap(v, std::string(text, strnlen(text, kh.keymap_size)), kh.repeat_rate,
                              kh.repeat_delay);
        break;
    }

    case XWM_MSG_POPUP_PLACED: {
        // Only the primary viewer places popups (it was asked).
        if (!v->is_primary || size < sizeof(xwm_popup_placed)) break;
        xwm_popup_placed m;
        memcpy(&m, data, sizeof(m));
        xdg_shell_popup_placed(sess->state, &m);
        break;
    }

    case XWM_MSG_POPUP_DONE: {
        if (!v->is_primary || size < sizeof(xwm_popup_done)) break;
        xwm_popup_done m;
        memcpy(&m, data, sizeof(m));
        xdg_shell_popup_done(sess->state, m.surface_id);
        break;
    }

    case XWM_MSG_SURFACE_CONFIGURE: {
        if (!v->is_primary) break;
        if (size < sizeof(xwm_surface_configure)) break;
        xwm_surface_configure c;
        memcpy(&c, data, sizeof(c));
        handle_surface_configure(sess->state, &c);
        break;
    }

    case XWM_MSG_INPUT_KEY: {
        claim_primary();
        if (size < sizeof(xwm_input_key)) break;
        xwm_input_key k;
        memcpy(&k, data, sizeof(k));
        // A key event carries no modifier state (the viewer sends modifier
        // changes separately), so don't forward its zeroed mods fields.
        if (k.key == XWM_KEY_MODIFIERS_ONLY)
            seat_send_modifiers(sess->state, k.surface_id, k.mods_depressed, k.mods_latched,
                                k.mods_locked, k.group);
        else
            seat_send_key(sess->state, k.surface_id, k.time_ms, k.key, k.state);
        break;
    }

    case XWM_MSG_INPUT_PTR: {
        if (size < sizeof(xwm_input_ptr)) break;
        xwm_input_ptr p;
        memcpy(&p, data, sizeof(p));

        const auto type = (xwm_ptr_event)p.event_type;

        // Window-geometry offset of a surface (pixels → wl_fixed).  The
        // viewer renders the cropped snapshot, so pointer coords arriving
        // here are relative to the cropped origin; add wgeom_x/y to get the
        // position in the original client surface coordinate space.
        auto geom_offset = [&](uint32_t surface_id, wl_fixed_t *ox, wl_fixed_t *oy) {
            *ox = *oy = 0;
            xwm_surface_data *s;
            wl_list_for_each(s, &sess->state->surfaces, link)
            {
                if (s->id == surface_id && s->wgeom_w > 0) {
                    *ox = wl_fixed_from_int(s->wgeom_x);
                    *oy = wl_fixed_from_int(s->wgeom_y);
                    return;
                }
            }
        };

        // Remember where this viewer's pointer is, primary or not.
        if (type == XWM_PTR_ENTER || type == XWM_PTR_MOTION) {
            v->ptr_inside  = true;
            v->ptr_surface = p.surface_id;
            v->ptr_x       = (wl_fixed_t)p.x;
            v->ptr_y       = (wl_fixed_t)p.y;
        } else if (type == XWM_PTR_LEAVE && p.surface_id == v->ptr_surface) {
            v->ptr_inside = false;
        }

        // A pointer enter, a button press or a scroll claims primary for
        // this viewer (the user is using it).  Motion alone doesn't (an idle
        // pointer resting in a window shouldn't steal control), nor do a
        // release or a leave, which may be stale after a switch: a stale
        // PTR_LEAVE must not un-enter the surface by reclaiming primary and
        // forwarding a spurious leave to the app.
        const bool press =
            type == XWM_PTR_BUTTON && p.button_state == WL_POINTER_BUTTON_STATE_PRESSED;
        if (type == XWM_PTR_ENTER) {
            claim_primary();
        } else if ((press || type == XWM_PTR_AXIS) && !v->is_primary) {
            claim_primary();
            // The switch dropped pointer focus: enter where this viewer's
            // pointer is before the button/scroll goes there.
            if (v->ptr_inside && v->ptr_surface == p.surface_id) {
                wl_fixed_t ox, oy;
                geom_offset(v->ptr_surface, &ox, &oy);
                seat_send_pointer_enter(sess->state, v->ptr_surface, v->ptr_x + ox, v->ptr_y + oy);
            }
        }

        // Only forward events from the current primary viewer.
        if (!v->is_primary) break;

        wl_fixed_t geom_ox, geom_oy;
        geom_offset(p.surface_id, &geom_ox, &geom_oy);

        switch (type) {
        case XWM_PTR_ENTER:
            seat_send_pointer_enter(sess->state, p.surface_id, (wl_fixed_t)p.x + geom_ox,
                                    (wl_fixed_t)p.y + geom_oy);
            break;
        case XWM_PTR_LEAVE:
            seat_send_pointer_leave(sess->state, p.surface_id);
            break;
        case XWM_PTR_MOTION:
            seat_send_pointer_motion(sess->state, p.surface_id, p.time_ms,
                                     (wl_fixed_t)p.x + geom_ox, (wl_fixed_t)p.y + geom_oy);
            break;
        case XWM_PTR_BUTTON:
            std::cout << "session: PTR_BUTTON surface_id=" << p.surface_id
                      << " state=" << p.button_state << std::endl;
            if (p.button_state == WL_POINTER_BUTTON_STATE_PRESSED)
                xdg_shell_dismiss_popups(sess->state, p.surface_id);
            seat_send_pointer_button(sess->state, p.surface_id, p.time_ms, p.button,
                                     p.button_state);
            break;
        case XWM_PTR_AXIS:
            seat_send_pointer_axis(sess->state, p.surface_id, p.time_ms, p.button, (wl_fixed_t)p.x);
            break;
        default:
            break;
        }
        break;
    }

    // Clipboard / DnD: only the primary viewer (the one the app's selection
    // and drags are offered to) may read app data or set the selection.
    case XWM_MSG_SEL_REQ: {
        // Viewer wants data from the app's clipboard source
        if (!v->is_primary) break;
        if (size < sizeof(xwm_sel_req)) break;
        xwm_sel_req req;
        memcpy(&req, data, sizeof(req));
        req.mime[sizeof(req.mime) - 1] = '\0';
        if (!sess->state->sel_source) break;
        begin_source_read(sess, sess->state->sel_source, req.mime, v->id, /*is_dnd=*/false);
        break;
    }

    case XWM_MSG_SEL_INCOMING: {
        // Viewer reports that the real compositor set a new selection
        if (!v->is_primary) break;
        if (size < sizeof(xwm_sel_offer_hdr) || size > MAX_SEL_OFFER_BYTES) break;
        xwm_sel_offer_hdr oh;
        memcpy(&oh, data, sizeof(oh));
        if (oh.num_mimes > MAX_SEL_MIMES) {
            fprintf(stderr, "session: SEL_INCOMING with %u MIME types rejected\n", oh.num_mimes);
            break;
        }
        std::vector<std::string> mimes;
        const char              *p   = (const char *)(data + sizeof(xwm_sel_offer_hdr));
        size_t                   rem = size - sizeof(xwm_sel_offer_hdr);
        bool                     ok  = true;
        for (uint32_t i = 0; i < oh.num_mimes; ++i) {
            size_t len = strnlen(p, rem);
            // Each entry must be NUL-terminated within the payload.
            if (len == rem) {
                ok = false;
                break;
            }
            // Skip entries that can't round-trip through xwm_sel_req.mime.
            if (len > 0 && len < sizeof(xwm_sel_req::mime)) mimes.emplace_back(p, len);
            p += len + 1;
            rem -= len + 1;
        }
        if (!ok) {
            fprintf(stderr, "session: malformed SEL_INCOMING rejected\n");
            break;
        }
        data_device_set_incoming_selection(sess->state, mimes);
        break;
    }

    case XWM_MSG_SEL_FETCHED: {
        // Viewer delivered data from the real compositor's selection.  Only
        // matched against requests sent to this viewer (see data_device).
        if (size < sizeof(xwm_sel_data_hdr)) break;
        xwm_sel_data_hdr dh;
        memcpy(&dh, data, sizeof(dh));
        dh.mime[sizeof(dh.mime) - 1] = '\0';
        const uint8_t *data_ptr      = data + sizeof(xwm_sel_data_hdr);
        size_t         avail         = size - sizeof(xwm_sel_data_hdr);
        uint32_t       nbytes        = (uint32_t)std::min((size_t)dh.nbytes, avail);
        data_device_deliver_incoming_fetch(sess->state, v->id, dh.mime, data_ptr, nbytes);
        break;
    }

    case XWM_MSG_DND_DATA_REQ: {
        // Viewer wants DnD data from the app's drag source
        if (!v->is_primary) break;
        if (size < sizeof(xwm_sel_req)) break;
        xwm_sel_req req;
        memcpy(&req, data, sizeof(req));
        req.mime[sizeof(req.mime) - 1] = '\0';
        if (!sess->state->dnd_source) break;
        begin_source_read(sess, sess->state->dnd_source, req.mime, v->id, /*is_dnd=*/true);
        break;
    }

    default:
        break;
    }
}

// Read everything currently available, then dispatch every complete message.
// Returns false if the viewer was disconnected.
static bool viewer_read(viewer_conn *v)
{
    bool eof = false;
    for (;;) {
        // Read straight into inbuf, growing it in 64 KiB steps.
        size_t old = v->inbuf.size();
        v->inbuf.resize(old + 65536);
        ssize_t n = recv(v->fd, v->inbuf.data() + old, 65536, MSG_DONTWAIT);
        if (n < 0) {
            v->inbuf.resize(old);
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            eof = true;
            break;
        }
        v->inbuf.resize(old + (size_t)n);
        if (n == 0) {
            eof = true;
            break;
        }

        // Don't buffer unboundedly ahead of parsing: one max message plus header.
        if (v->inbuf.size() > MAX_INBOUND_PAYLOAD + 2 * sizeof(xwm_msg_header)) break;
    }

    // Parse complete messages.
    size_t off = 0;
    while (!v->dead && v->inbuf.size() - off >= sizeof(xwm_msg_header)) {
        xwm_msg_header hdr;
        memcpy(&hdr, v->inbuf.data() + off, sizeof(hdr));
        // Reject oversized payloads before buffering them — prevents OOM
        // from malformed messages.
        if (hdr.payload_length > MAX_INBOUND_PAYLOAD) {
            fprintf(stderr, "session: payload %u exceeds limit, disconnecting\n",
                    hdr.payload_length);
            viewer_disconnect(v);
            return false;
        }
        size_t total = sizeof(hdr) + hdr.payload_length;
        if (v->inbuf.size() - off < total) break; // wait for the rest
        handle_viewer_message(v, hdr, v->inbuf.data() + off + sizeof(hdr), hdr.payload_length);
        off += total;
    }
    if (v->dead) return false;
    if (off > 0) v->inbuf.erase(v->inbuf.begin(), v->inbuf.begin() + (ptrdiff_t)off);
    // Release memory held after a large message has been consumed.
    if (v->inbuf.capacity() > (size_t)1024 * 1024 && v->inbuf.size() < 65536)
        std::vector<uint8_t>(v->inbuf).swap(v->inbuf);

    if (eof) {
        viewer_disconnect(v);
        return false;
    }

    // Bound memory held by incomplete messages across all viewers.
    if (!v->inbuf.empty()) {
        size_t total = 0;
        for (auto *o : v->sess->viewers)
            if (!o->dead) total += o->inbuf.size();
        if (total > MAX_INBOUND_TOTAL) {
            fprintf(stderr,
                    "session: pending viewer input %zu bytes exceeds limit, "
                    "disconnecting fd=%d\n",
                    total, v->fd);
            viewer_disconnect(v);
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// fd callback for a viewer socket: readable and/or writable
// ---------------------------------------------------------------------------
static int on_viewer_event(int /*fd*/, uint32_t mask, void *data)
{
    auto *v = (viewer_conn *)data;
    if (v->dead) return 0;

    if (mask & WL_EVENT_WRITABLE) viewer_flush(v);
    if (v->dead) return 0;

    // Drain readable data even on HANGUP so a final message isn't lost.
    if (mask & (WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        if (!viewer_read(v)) return 0;
    }

    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) viewer_disconnect(v);
    return 0;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void session_surface_move_requested(struct xwm_state *state, uint32_t surface_id)
{
    if (!state || !state->session) return;
    xwm_surface_move msg{};
    msg.surface_id = surface_id;
    send_to_primary(state->session, XWM_MSG_SURFACE_MOVE, &msg, sizeof(msg));
}

void session_surface_resize_requested(struct xwm_state *state, uint32_t surface_id, uint32_t edges)
{
    if (!state || !state->session) return;
    xwm_surface_resize msg{};
    msg.surface_id = surface_id;
    msg.edges      = edges;
    send_to_primary(state->session, XWM_MSG_SURFACE_RESIZE, &msg, sizeof(msg));
}

void session_surface_maximize_requested(struct xwm_state *state, uint32_t surface_id)
{
    if (!state || !state->session) return;
    xwm_surface_maximize msg{};
    msg.surface_id = surface_id;
    send_to_primary(state->session, XWM_MSG_SURFACE_MAXIMIZE, &msg, sizeof(msg));
}

void session_surface_unmaximize_requested(struct xwm_state *state, uint32_t surface_id)
{
    if (!state || !state->session) return;
    xwm_surface_unmaximize msg{};
    msg.surface_id = surface_id;
    send_to_primary(state->session, XWM_MSG_SURFACE_UNMAXIMIZE, &msg, sizeof(msg));
}

bool session_init(struct xwm_state *state, const char *name)
{
    auto *sess     = new xwm_session{};
    sess->state    = state;
    sess->name     = name;
    state->session = sess;

    // Frame compression: XWM_FRAME_COMPRESS=0 disables it; updates larger
    // than XWM_FRAME_COMPRESS_MAX bytes (raw) are compressed on a worker
    // thread, or sent uncompressed with XWM_FRAME_WORKER=0.
    if (const char *c = getenv("XWM_FRAME_COMPRESS"))
        sess->frame_opts.compress = strcmp(c, "0") != 0;
    if (const char *m = getenv("XWM_FRAME_COMPRESS_MAX")) {
        char *end            = nullptr;
        errno                = 0;
        unsigned long long n = strtoull(m, &end, 10);
        if (m[0] >= '0' && m[0] <= '9' && end != m && *end == '\0' && errno == 0 && n <= SIZE_MAX)
            sess->frame_opts.compress_max_bytes = (size_t)n;
        else
            fprintf(stderr, "session: ignoring invalid XWM_FRAME_COMPRESS_MAX=%s\n", m);
    }

    {
        const char *wk = getenv("XWM_FRAME_WORKER");
        if (!wk || strcmp(wk, "0") != 0) frame_worker_start(sess);
    }

    if (const char *lim = getenv("XWM_VIEWER_QUEUE_LIMIT")) {
        char *end            = nullptr;
        errno                = 0;
        unsigned long long v = strtoull(lim, &end, 10);
        // strtoull accepts a leading '-' (wrapping the value); require digits only.
        if (lim[0] >= '0' && lim[0] <= '9' && end != lim && *end == '\0' && errno == 0 && v > 0 &&
            v <= SIZE_MAX)
            sess->outbound_limit = (size_t)v;
        else
            fprintf(stderr, "session: ignoring invalid XWM_VIEWER_QUEUE_LIMIT=%s\n", lim);
    }

    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || !*runtime) runtime = "/tmp";
    snprintf(sess->sock_path, sizeof(sess->sock_path), "%s/xwm-%s.viewer.sock", runtime, name);

    // Remove stale socket
    unlink(sess->sock_path);

    sess->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (sess->listen_fd < 0) {
        perror("session: socket");
        return false;
    }

    struct sockaddr_un addr {
    };
    addr.sun_family = AF_UNIX;
    // sock_path is at most 107 chars (XDG_RUNTIME_DIR is typically short)
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sess->sock_path);

    if (bind(sess->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("session: bind");
        close(sess->listen_fd);
        return false;
    }
    // Restrict socket to owner only — prevents other local users from attaching
    if (chmod(sess->sock_path, 0700) < 0) perror("session: chmod viewer socket");
    if (listen(sess->listen_fd, 8) < 0) {
        perror("session: listen");
        close(sess->listen_fd);
        return false;
    }

    sess->accept_source =
        wl_event_loop_add_fd(wl_display_get_event_loop(state->display), sess->listen_fd,
                             WL_EVENT_READABLE, on_viewer_accept, sess);

    // Keepalive timer (5s)
    sess->ping_timer =
        wl_event_loop_add_timer(wl_display_get_event_loop(state->display), on_ping_timer, sess);
    wl_event_source_timer_update(sess->ping_timer, 5000);

    std::cout << "session: viewer socket " << sess->sock_path << std::endl;
    return true;
}

// ---------------------------------------------------------------------------
// FRAME compression worker
// ---------------------------------------------------------------------------
static void frame_worker_run(frame_worker *w)
{
    for (;;) {
        std::shared_ptr<frame_job> j;
        {
            std::unique_lock<std::mutex> lock(w->mu);
            w->cv.wait(lock, [w] { return w->stop || !w->todo.empty(); });
            if (w->stop) return;
            j = std::move(w->todo.front());
            w->todo.pop_front();
        }
        auto msg = std::make_shared<std::vector<uint8_t>>();
        xwm_encode_frame(*msg, sizeof(xwm_msg_header), j->surface_id, j->w, j->h, j->fmt, j->scale,
                         j->pixels.data(), j->rects, j->opts);
        const size_t payload = msg->size() - sizeof(xwm_msg_header);
        if (payload <= UINT32_MAX) {
            xwm_msg_header hdr{(uint32_t)XWM_MSG_FRAME, (uint32_t)payload};
            memcpy(msg->data(), &hdr, sizeof(hdr));
            j->msg = std::move(msg);
        }
        j->pixels.clear();
        j->pixels.shrink_to_fit();
        {
            std::lock_guard<std::mutex> lock(w->mu);
            w->done.push_back(std::move(j));
        }
        uint64_t one = 1;
        ssize_t  n;
        do n = write(w->efd, &one, sizeof(one));
        while (n < 0 && errno == EINTR);
        // (EAGAIN: the counter is full, so the loop is woken anyway)
    }
}

// The worker finished jobs: deliver them and flush the viewers waiting.
static int on_frame_worker_done(int fd, uint32_t, void *data)
{
    auto    *sess = (xwm_session *)data;
    uint64_t count;
    ssize_t  n = read(fd, &count, sizeof(count));
    (void)n;
    std::deque<std::shared_ptr<frame_job>> done;
    {
        std::lock_guard<std::mutex> lock(sess->worker->mu);
        done.swap(sess->worker->done);
    }
    for (auto &j : done) {
        j->finished = true;
        auto &jf    = sess->jobs_in_flight;
        jf.erase(std::remove(jf.begin(), jf.end(), j), jf.end());
        if (!j->msg) {
            fprintf(stderr, "session: FRAME for surface %u exceeds wire limit, dropped\n",
                    j->surface_id);
        } else if (find_surface(sess->state, j->surface_id)) {
            // Later viewers needing this update can reuse it (unless the
            // surface went meanwhile: its cache entry is gone for good).
            frame_cache &cache = sess->frame_cache_by_surface[j->surface_id];
            if (cache.snapshot_gen <= j->snapshot_gen) {
                cache.snapshot_gen = j->snapshot_gen;
                cache.rects        = j->rects;
                cache.buf          = j->msg;
            }
        }
        for (uint64_t id : j->waiters)
            if (viewer_conn *v = viewer_by_id(sess, id)) viewer_flush(v);
    }
    reap_dead_viewers(sess);
    return 0;
}

static void frame_worker_start(xwm_session *sess)
{
    auto *w = new frame_worker;
    w->efd  = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (w->efd < 0) {
        perror("session: eventfd (frame compression worker disabled)");
        delete w;
        return;
    }
    w->source = wl_event_loop_add_fd(wl_display_get_event_loop(sess->state->display), w->efd,
                                     WL_EVENT_READABLE, on_frame_worker_done, sess);
    // Without its wakeup or its thread, the worker can't deliver: big
    // FRAMEs are then sent raw, as with XWM_FRAME_WORKER=0.
    if (!w->source) {
        fprintf(stderr, "session: can't watch the eventfd (frame compression worker disabled)\n");
        close(w->efd);
        delete w;
        return;
    }
    try {
        w->thread = std::thread(frame_worker_run, w);
    } catch (const std::system_error &e) {
        fprintf(stderr, "session: can't start the frame compression worker: %s\n", e.what());
        wl_event_source_remove(w->source);
        close(w->efd);
        delete w;
        return;
    }
    sess->worker = w;
}

static void frame_worker_stop(xwm_session *sess)
{
    frame_worker *w = sess->worker;
    if (!w) return;
    {
        std::lock_guard<std::mutex> lock(w->mu);
        w->stop = true;
    }
    w->cv.notify_one();
    w->thread.join();
    if (w->source) wl_event_source_remove(w->source);
    close(w->efd);
    delete w;
    sess->worker = nullptr;
    sess->jobs_in_flight.clear();
}

void session_destroy(struct xwm_state *state)
{
    auto *sess = state->session;
    if (!sess) return;

    frame_worker_stop(sess);

    // Close viewer connections (removes their event sources first)
    for (auto *v : sess->viewers) viewer_disconnect(v);
    reap_dead_viewers(sess);

    if (sess->accept_source) {
        wl_event_source_remove(sess->accept_source);
        sess->accept_source = nullptr;
    }
    if (sess->ping_timer) {
        wl_event_source_remove(sess->ping_timer);
        sess->ping_timer = nullptr;
    }

    // Cancel any outstanding pipe reads
    for (auto *pr : sess->pending_reads) {
        if (pr->source) {
            wl_event_source_remove(pr->source);
            pr->source = nullptr;
        }
        if (pr->read_fd >= 0) {
            close(pr->read_fd);
            pr->read_fd = -1;
        }
        delete pr;
    }
    sess->pending_reads.clear();

    // Close listening socket and remove the Unix socket file
    if (sess->listen_fd >= 0) {
        close(sess->listen_fd);
        sess->listen_fd = -1;
    }
    unlink(sess->sock_path);

    delete sess;
    state->session = nullptr;
}

void session_broadcast_frame(struct xwm_state *state, struct xwm_surface_data *surf,
                             const pixman_region32_t *damage)
{
    auto *sess = state->session;
    if (!sess || surf->snapshot.empty()) return;
    surf->snapshot_gen++;

    // Don't broadcast surfaces that have no role — this covers wl_surfaces whose
    // xdg_popup was destroyed (role reset to NONE) but whose wl_surface is kept
    // alive by the client (GTK4 pattern).  If the surface later gets a new role
    // (e.g. reused for a new popup), it will be announced at that point.
    if (surf->role == XWM_SURFACE_ROLE_NONE) return;

    // On the first commit for any surface, announce it to all viewers before
    // the frame so they can set up the right surface type (popup vs toplevel).
    bool announce = !surf->announced;
    if (announce) {
        surf->announced          = true;
        surf->viewer_input_valid = false; // viewers start from "the whole surface"

        xwm_surface_new sn{};
        sn.surface_id = surf->id;
        sn.width      = (uint32_t)surf->snapshot_width;
        sn.height     = (uint32_t)surf->snapshot_height;
        sn.format     = surf->snapshot_format;
        sn.role       = surf->role;
        sn.parent_id  = surf->popup_parent;
        int32_t px, py;
        surface_popup_viewer_pos(state, surf, &px, &py);
        sn.popup_x = px;
        sn.popup_y = py;
        for (auto *v : sess->viewers)
            if (!v->dead) viewer_forget_surface(v, surf->id);
        broadcast(sess, build_msg(XWM_MSG_SURFACE_NEW, &sn, sizeof(sn)));

        if (!surf->app_id.empty()) {
            xwm_surface_app_id sa{};
            sa.surface_id = sn.surface_id;
            strncpy(sa.app_id, surf->app_id.c_str(), sizeof(sa.app_id) - 1);
            broadcast(sess, build_msg(XWM_MSG_SURFACE_APP_ID, &sa, sizeof(sa)));
        }
        // Its input region (if limited) before its first frame
        surface_update_viewer_input(state, surf);
    }

    // Index loop: viewer_mark_frame may disconnect (but never erases) viewers.
    for (size_t i = 0; i < sess->viewers.size(); ++i)
        if (!sess->viewers[i]->dead)
            viewer_mark_frame(sess->viewers[i], surf->id, announce ? nullptr : damage);
}

void session_surface_removed(struct xwm_state *state, uint32_t surface_id)
{
    auto *sess = state->session;
    if (!sess) return;

    for (auto *v : sess->viewers)
        if (!v->dead) viewer_forget_surface(v, surface_id);
    sess->frame_cache_by_surface.erase(surface_id);

    xwm_surface_del sd{surface_id};
    broadcast(sess, build_msg(XWM_MSG_SURFACE_DEL, &sd, sizeof(sd)));
}

void session_surface_set_title(struct xwm_state *state, uint32_t surface_id, const char *title)
{
    auto *sess = state->session;
    if (!sess) return;

    xwm_surface_title st{surface_id};
    strncpy(st.title, title, sizeof(st.title) - 1);
    broadcast(sess, build_msg(XWM_MSG_SURFACE_TITLE, &st, sizeof(st)));
}

void session_surface_set_app_id(struct xwm_state *state, uint32_t surface_id, const char *app_id)
{
    auto *sess = state->session;
    if (!sess) return;

    xwm_surface_app_id sa{surface_id};
    strncpy(sa.app_id, app_id, sizeof(sa.app_id) - 1);
    broadcast(sess, build_msg(XWM_MSG_SURFACE_APP_ID, &sa, sizeof(sa)));
}

const char *session_socket_path(struct xwm_state *state)
{
    if (!state->session) return nullptr;
    return state->session->sock_path;
}

// ---------------------------------------------------------------------------
// Clipboard / DnD senders
// ---------------------------------------------------------------------------

void session_send_sel_offer(struct xwm_state *state, const uint8_t *payload, uint32_t len)
{
    auto *sess = state->session;
    if (!sess) return;
    send_to_primary(sess, XWM_MSG_SEL_OFFER, payload, len);
}

void session_send_sel_clear(struct xwm_state *state)
{
    auto *sess = state->session;
    if (!sess) return;
    send_to_primary(sess, XWM_MSG_SEL_CLEAR, nullptr, 0);
}

uint64_t session_send_sel_fetch(struct xwm_state *state, const char *mime)
{
    auto *sess = state->session;
    if (!sess) return 0;
    viewer_conn *v = primary_viewer(sess);
    if (!v) return 0;
    xwm_sel_req req{};
    strncpy(req.mime, mime, sizeof(req.mime) - 1);
    viewer_send(v, XWM_MSG_SEL_FETCH, &req, sizeof(req));
    // viewer_send may have disconnected it (queue limit); then nobody will answer.
    return v->dead ? 0 : v->id;
}

void session_send_dnd_start(struct xwm_state *state, const std::vector<uint8_t> &payload)
{
    auto *sess = state->session;
    if (!sess) return;
    send_to_primary(sess, XWM_MSG_DND_START, payload.data(), (uint32_t)payload.size());
}

void session_send_dnd_cancel(struct xwm_state *state)
{
    auto *sess = state->session;
    if (!sess) return;
    send_to_primary(sess, XWM_MSG_DND_CANCEL, nullptr, 0);
}

void session_send_cursor(struct xwm_state *state, struct xwm_surface_data *surf, int32_t hotspot_x,
                         int32_t hotspot_y)
{
    auto *sess = state->session;
    if (!sess) return;

    xwm_cursor hdr{};
    hdr.hotspot_x = hotspot_x;
    hdr.hotspot_y = hotspot_y;
    hdr.width     = surf ? (uint32_t)surf->snapshot_width : 0;
    hdr.height    = surf ? (uint32_t)surf->snapshot_height : 0;
    hdr.scale     = surf ? (uint32_t)std::max(surf->snapshot_scale, 1) : 1;

    const bool has_px = surf && !surf->snapshot.empty();
    broadcast(sess,
              build_msg2(XWM_MSG_CURSOR, &hdr, sizeof(hdr),
                         has_px ? surf->snapshot.data() : nullptr,
                         has_px ? surf->snapshot.size() : 0),
              CURSOR_KEY);
}

void session_popup_moved(struct xwm_state *state, const xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess) return;
    int32_t x, y;
    surface_popup_viewer_pos(state, surf, &x, &y);
    xwm_popup_position msg{surf->id, x, y};
    broadcast(sess, build_msg(XWM_MSG_POPUP_POSITION, &msg, sizeof(msg)));
}

void session_surface_input_region(struct xwm_state *state, const xwm_surface_data *surf)
{
    auto *sess = state->session;
    if (!sess) return;
    auto p = input_region_payload(surf);
    broadcast(sess, build_msg(XWM_MSG_SURFACE_INPUT_REGION, p.data(), (uint32_t)p.size()));
}

bool session_popup_place(struct xwm_state *state, const xwm_popup_place &msg)
{
    auto *sess = state->session;
    if (!sess) return false;
    viewer_conn *v = primary_viewer(sess);
    if (!v) return false;
    viewer_send(v, XWM_MSG_POPUP_PLACE, &msg, sizeof(msg));
    return true;
}

void session_popup_abandon(struct xwm_state *state, uint32_t surface_id)
{
    auto *sess = state->session;
    if (!sess) return;
    xwm_popup_abandon m{surface_id};
    broadcast(sess, build_msg(XWM_MSG_POPUP_ABANDON, &m, sizeof(m)));
}
