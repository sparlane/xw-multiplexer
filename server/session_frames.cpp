#include "session.hpp"
#include "session_impl.hpp"
#include "state.hpp"
#include "compositor.hpp"
#include "xdg_shell.hpp"
#include "../common/wire.hpp"
#include "../common/frame_codec.hpp"
#include <wayland-server.h>

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <system_error>
#include <algorithm>
#include <zlib.h>

// FRAMEs are not encoded when a surface commits: each viewer accumulates
// damage per surface and holds at most one placeholder queue entry per
// surface, encoded from the latest snapshot when it reaches the front of
// the viewer's queue (see session_impl.hpp).  Big updates are compressed
// on a worker thread.

// ---------------------------------------------------------------------------
// Per-viewer frames
// ---------------------------------------------------------------------------

// More rects than this are sent as their bounding box instead.
static constexpr int MAX_FRAME_RECTS = 64;
// A viewer's accumulated damage for a surface is collapsed to its bounding
// box beyond this many rects, so a stalled viewer can't make each union
// slower and the region bigger without limit.
static constexpr int MAX_DIRTY_RECTS = 256;

// Record damage to `surface_id` for viewer v (nullptr = whole surface) and
// make sure a FRAME for it is queued.
void viewer_mark_frame(viewer_conn *v, uint32_t surface_id, const pixman_region32_t *damage)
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
void viewer_forget_surface(viewer_conn *v, uint32_t surface_id)
{
    // A worker job and its continuation can both be queued. A message
    // already being written must finish to preserve stream framing.
    auto &q = v->outq;
    q.erase(std::remove_if(q.begin(), q.end(),
                           [v, surface_id](const out_msg &m) {
                               if (m.frame_surface != surface_id || m.off) return false;
                               if (m.buf) v->out_bytes -= m.buf->size();
                               return true;
                           }),
            q.end());
    v->surfaces.erase(surface_id);
}

// Through version 26 a rectangle requires an existing framebuffer. Give
// those viewers a full, compressed zero image on first use or resize.
// Stream from a fixed block instead of allocating another surface.
static std::shared_ptr<std::vector<uint8_t>> legacy_base(uint32_t id, uint32_t w, uint32_t h,
                                                         uint32_t fmt, uint32_t scale)
{
    static const uint8_t zeros[65536]{};
    z_stream             zs{};
    if (deflateInit(&zs, Z_BEST_SPEED) != Z_OK) return nullptr;
    auto             msg    = std::make_shared<std::vector<uint8_t>>();
    constexpr size_t prefix = sizeof(xwm_msg_header) + sizeof(xwm_frame);
    size_t           left   = (size_t)w * h * 4;
    int              rc     = Z_OK;
    while (rc == Z_OK) {
        if (!zs.avail_in && left) {
            zs.next_in  = const_cast<uint8_t *>(zeros);
            zs.avail_in = (uInt)std::min(left, sizeof(zeros));
            left -= zs.avail_in;
        }
        if (!zs.avail_out) {
            msg->resize(prefix + zs.total_out + sizeof(zeros));
            zs.next_out  = msg->data() + prefix + zs.total_out;
            zs.avail_out = sizeof(zeros);
        }
        rc = deflate(&zs, left ? Z_NO_FLUSH : Z_FINISH);
    }
    const auto n = (uint32_t)zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END || !xwm_frame_fits(0, n)) return nullptr;
    msg->resize(prefix + n);
    xwm_msg_header header{XWM_MSG_FRAME, (uint32_t)sizeof(xwm_frame) + n};
    xwm_frame      frame{id, w, h, fmt, XWM_ENC_ZLIB, 0, n, scale};
    memcpy(msg->data(), &header, sizeof(header));
    memcpy(msg->data() + sizeof(header), &frame, sizeof(frame));
    return msg;
}

// The worker and the event loop must make identical framing decisions.
static std::shared_ptr<std::vector<uint8_t>> encode_message(uint32_t id, uint32_t w, uint32_t h,
                                                            uint32_t fmt, uint32_t scale,
                                                            const uint8_t               *pixels,
                                                            const std::vector<xwm_rect> &rects,
                                                            const xwm_encode_options    &opts)
{
    if (!pixels) return legacy_base(id, w, h, fmt, scale);
    auto msg = std::make_shared<std::vector<uint8_t>>();
    if (!xwm_encode_frame(*msg, sizeof(xwm_msg_header), id, w, h, fmt, scale, pixels, rects, opts))
        return nullptr;
    xwm_msg_header hdr{XWM_MSG_FRAME, (uint32_t)(msg->size() - sizeof(xwm_msg_header))};
    memcpy(msg->data(), &hdr, sizeof(hdr));
    return msg;
}

// Encode the FRAME `v` needs for `surface_id`.  Returns it, or null with
// *job set when it goes to the worker (or is already being compressed
// there), or null with no job when there's nothing to send.
std::shared_ptr<const std::vector<uint8_t>>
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

    if (!xwm_valid_frame_size(w, h) || !sc || sc > XWM_MAX_BUFFER_SCALE) {
        vs.full     = true;
        vs.next_row = 0;
        return nullptr;
    }
    const bool resized = vs.width != w || vs.height != h || vs.format != fmt || vs.scale != sc;
    if (resized) vs.next_row = 0;

    // Damage rects, unless this viewer needs (or would be better off with)
    // the whole surface.
    std::vector<xwm_rect> rects;
    if (!vs.next_row && !vs.full && !resized) {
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
    if (!vs.next_row) {
        vs.full = false;
        pixman_region32_clear(&vs.dirty);
    }
    vs.width  = w;
    vs.height = h;
    vs.format = fmt;
    vs.scale  = sc;

    xwm_encode_options opts = v->sess->frame_opts;
    opts.zstd               = v->sess->zstd && v->version >= 12;
    const uint8_t *pixels   = surf->snapshot.data();
    uint64_t       raw      = rects.empty() ? (uint64_t)w * h * 4 : 0;
    for (const auto &r : rects) raw += (uint64_t)r.w * r.h * 4;
    if (!xwm_frame_fits(rects.size(), raw)) {
        if (resized && v->version < XWM_FRAME_BANDS_VERSION) {
            pixels  = nullptr; // initialize a legacy framebuffer before the strips
            vs.full = true;
        } else {
            // Bound the time a large window monopolizes the connection.
            // Revisit the newest snapshot between strips. Damage arriving
            // during the transfer stays queued for a final catch-up update.
            constexpr uint32_t budget = 8u * 1024 * 1024;
            static_assert(budget <= XWM_MAX_VIEWER_PAYLOAD);
            constexpr uint32_t capacity = budget - sizeof(xwm_frame) - sizeof(xwm_rect);
            const uint32_t     rows     = std::min(h - vs.next_row, capacity / (w * 4));
            rects                       = {{0, (uint16_t)vs.next_row, (uint16_t)w, (uint16_t)rows}};
            raw                         = (uint64_t)rows * w * 4;
            opts.band                   = v->version >= XWM_FRAME_BANDS_VERSION;
            vs.next_row += rows;
            if (vs.next_row == h) vs.next_row = 0;
        }
        if (vs.next_row || vs.full || pixman_region32_not_empty(&vs.dirty)) {
            vs.queued = true;
            v->outq.push_back({nullptr, 0, 0, surface_id});
        }
    }

    // Another viewer may already have needed exactly this update.
    frame_cache &cache = v->sess->frame_cache_by_surface[surface_id];
    if (cache.snapshot_gen == surf->snapshot_gen && cache.zstd == opts.zstd &&
        cache.band == opts.band && cache.rects.size() == rects.size() &&
        (rects.empty() ||
         memcmp(cache.rects.data(), rects.data(), rects.size() * sizeof(xwm_rect)) == 0)) {
        if (auto shared = cache.buf.lock()) return shared;
    }

    // Too big to compress on the event loop: the worker does it.
    xwm_session *sess = v->sess;
    if (sess->worker && (!pixels || (opts.compress && raw > opts.compress_max_bytes))) {
        for (const auto &j : sess->jobs_in_flight) {
            if (j->surface_id == surface_id && j->snapshot_gen == surf->snapshot_gen &&
                j->opts.zstd == opts.zstd && j->opts.band == opts.band &&
                j->rects.size() == rects.size() &&
                (rects.empty() ||
                 memcmp(j->rects.data(), rects.data(), rects.size() * sizeof(xwm_rect)) == 0)) {
                j->waiters.push_back(v->id);
                *job = j;
                return nullptr;
            }
        }
        auto j          = std::make_shared<frame_job>();
        j->surface_id   = surface_id;
        j->w            = w;
        j->h            = h;
        j->fmt          = fmt;
        j->scale        = sc;
        j->snapshot_gen = surf->snapshot_gen;
        if (pixels) {
            // Copy only the rows this job needs, never a whole large snapshot per strip.
            j->pixels.resize((size_t)raw);
            xwm_gather_pixels(j->pixels.data(), w, h, pixels, rects);
        }
        j->rects                   = rects;
        j->opts                    = opts;
        j->opts.packed             = true;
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

    auto msg = encode_message(surface_id, w, h, fmt, sc, pixels, rects, opts);
    if (!msg) {
        // Cancel the continuation just appended above. A later commit
        // must restart the transfer, including any legacy base.
        if (vs.queued) v->outq.pop_back();
        v->surfaces.erase(vit);
        return nullptr;
    }

    cache.snapshot_gen = surf->snapshot_gen;
    cache.zstd         = opts.zstd;
    cache.band         = opts.band;
    cache.rects        = std::move(rects);
    cache.buf          = msg;
    return msg;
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
        j->msg = encode_message(j->surface_id, j->w, j->h, j->fmt, j->scale,
                                j->pixels.empty() ? nullptr : j->pixels.data(), j->rects, j->opts);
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
            fprintf(stderr, "session: could not encode FRAME for surface %u\n", j->surface_id);
        } else if (auto *surf = find_surface(sess->state, j->surface_id);
                   surf && surf->announced && surf->snapshot_gen == j->snapshot_gen) {
            // Later viewers needing this update can reuse it (unless the
            // surface went meanwhile: its cache entry is gone for good).
            frame_cache &cache = sess->frame_cache_by_surface[j->surface_id];
            if (cache.snapshot_gen <= j->snapshot_gen) {
                cache.snapshot_gen = j->snapshot_gen;
                cache.zstd         = j->opts.zstd;
                cache.band         = j->opts.band;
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

void frame_worker_start(xwm_session *sess)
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

void frame_worker_stop(xwm_session *sess)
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

void session_broadcast_frame(struct xwm_state *state, struct xwm_surface_data *surf,
                             const pixman_region32_t *damage)
{
    auto *sess = state->session;
    if (!sess || surf->snapshot.empty()) return;
    if (surf->popup_parent) {
        auto *parent = find_surface(state, surf->popup_parent);
        if (!parent || !parent->announced) return;
    }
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
        surf->announced           = true;
        surf->viewer_input_valid  = false; // viewers start from "the whole surface"
        surf->viewer_geom_valid   = false; // and no window geometry
        surf->viewer_limits_valid = false; // or size limits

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
        viewers_broadcast(sess, build_msg(XWM_MSG_SURFACE_NEW, &sn, sizeof(sn)));

        if (!surf->title.empty()) {
            xwm_surface_title st{};
            st.surface_id = sn.surface_id;
            strncpy(st.title, surf->title.c_str(), sizeof(st.title) - 1);
            viewers_broadcast(sess, build_msg(XWM_MSG_SURFACE_TITLE, &st, sizeof(st)));
        }
        if (!surf->app_id.empty()) {
            xwm_surface_app_id sa{};
            sa.surface_id = sn.surface_id;
            strncpy(sa.app_id, surf->app_id.c_str(), sizeof(sa.app_id) - 1);
            viewers_broadcast(sess, build_msg(XWM_MSG_SURFACE_APP_ID, &sa, sizeof(sa)));
        }
        // Its viewport, and its sub-surfaces' stacking if the app changed it
        if (surf->snapshot_vp) session_surface_viewport(state, surf);
        session_surface_stack(state, surf);
        // Its input region (if limited) and window geometry before its first
        // frame
        surface_update_viewer_input(state, surf);
        surface_update_viewer_geometry(state, surf);
        surface_update_viewer_size_limits(state, surf);
        if (surf->decoration_mode) session_surface_decoration(state, surf);
        if (surf->toplevel_parent) session_surface_parent(state, surf);
        xdg_shell_surface_announced(surf);
    }

    // Index loop: viewer_mark_frame may disconnect (but never erases) viewers.
    for (size_t i = 0; i < sess->viewers.size(); ++i)
        if (viewer_live(sess->viewers[i]))
            viewer_mark_frame(sess->viewers[i], surf->id, announce ? nullptr : damage);
}
