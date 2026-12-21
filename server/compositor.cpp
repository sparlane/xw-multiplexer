#include "compositor.hpp"
#include "presentation.hpp"
#include "../common/log.hpp"
#include "state.hpp"
#include "session.hpp"
#include "seat.hpp"
#include "output.hpp"
#include "xdg_shell.hpp"
#include "viewporter.hpp"
#include "fractional_scale.hpp"
#include "../viewporter-server.h"
#include <wayland-server.h>
#include <wayland-server-protocol.h>
#include <algorithm>
#include <unordered_map>
#include <cmath>
#include <string.h>
#include <iostream>

// ---------------------------------------------------------------------------
// wl_region (minimal — stores rect list for input/opaque regions)
// ---------------------------------------------------------------------------

struct xwm_region_data {
    pixman_region32_t region;
};

// Coordinates are kept within +-2^30 so pixman's int arithmetic (x + w) can't
// overflow whatever the client sends.
static constexpr int64_t REGION_COORD_LIMIT = (int64_t)1 << 30;
static bool clamp_rect(int32_t x, int32_t y, int32_t w, int32_t h, int *x1, int *y1, unsigned *cw,
                       unsigned *ch)
{
    if (w <= 0 || h <= 0) return false;
    int64_t lo_x = std::clamp<int64_t>(x, -REGION_COORD_LIMIT, REGION_COORD_LIMIT);
    int64_t lo_y = std::clamp<int64_t>(y, -REGION_COORD_LIMIT, REGION_COORD_LIMIT);
    int64_t hi_x = std::clamp<int64_t>((int64_t)x + w, -REGION_COORD_LIMIT, REGION_COORD_LIMIT);
    int64_t hi_y = std::clamp<int64_t>((int64_t)y + h, -REGION_COORD_LIMIT, REGION_COORD_LIMIT);
    if (hi_x <= lo_x || hi_y <= lo_y) return false;
    *x1 = (int)lo_x;
    *y1 = (int)lo_y;
    *cw = (unsigned)(hi_x - lo_x);
    *ch = (unsigned)(hi_y - lo_y);
    return true;
}

// Too many rectangles: keep the bounding box instead.
static void region_cap(pixman_region32_t *r)
{
    if (pixman_region32_n_rects(r) <= XWM_MAX_REGION_RECTS) return;
    pixman_box32_t e = *pixman_region32_extents(r);
    pixman_region32_fini(r);
    pixman_region32_init_rect(r, e.x1, e.y1, (unsigned)(e.x2 - e.x1), (unsigned)(e.y2 - e.y1));
}

static void region_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
static void region_add(wl_client *, wl_resource *res, int32_t x, int32_t y, int32_t w, int32_t h)
{
    auto    *d = (xwm_region_data *)wl_resource_get_user_data(res);
    int      x1, y1;
    unsigned cw, ch;
    if (!clamp_rect(x, y, w, h, &x1, &y1, &cw, &ch)) return;
    pixman_region32_union_rect(&d->region, &d->region, x1, y1, cw, ch);
    region_cap(&d->region);
}
static void region_subtract(wl_client *, wl_resource *res, int32_t x, int32_t y, int32_t w,
                            int32_t h)
{
    auto    *d = (xwm_region_data *)wl_resource_get_user_data(res);
    int      x1, y1;
    unsigned cw, ch;
    if (!clamp_rect(x, y, w, h, &x1, &y1, &cw, &ch)) return;
    pixman_region32_t cut;
    pixman_region32_init_rect(&cut, x1, y1, cw, ch);
    pixman_region32_subtract(&d->region, &d->region, &cut);
    pixman_region32_fini(&cut);
    region_cap(&d->region);
}

static const struct wl_region_interface region_implementation = {
    .destroy  = region_destroy,
    .add      = region_add,
    .subtract = region_subtract,
};

// A wl_subsurface.  surface_res / parent_res are null once that surface is
// destroyed (the wl_subsurface is then inert).
struct xwm_subsurface_data {
    wl_resource *subsurface_res;
    wl_resource *surface_res;
    wl_resource *parent_res;
    // set_position is applied when the parent's state is (its next commit)
    bool    position_pending = false;
    int32_t pending_x = 0, pending_y = 0;
    // Synchronized mode (the default): the surface's commits are cached and
    // applied with the parent's state.
    bool sync = true;
};

// A slot's buffer reference, cleared if the client destroys the buffer
// (attached but not yet applied, or a non-shm buffer still current).
static void buffer_ref_destroyed(wl_listener *l, void *)
{
    xwm_surface_pending *p = wl_container_of(l, p, buffer_destroy);
    wl_list_remove(&p->buffer_destroy.link);
    wl_list_init(&p->buffer_destroy.link);
    p->buffer     = nullptr;
    p->has_buffer = false; // a destroyed buffer isn't an explicit attach(NULL)
}

static void set_buffer(xwm_surface_pending &p, wl_resource *buffer)
{
    wl_list_remove(&p.buffer_destroy.link);
    wl_list_init(&p.buffer_destroy.link);
    p.buffer = buffer;
    if (buffer) {
        p.buffer_destroy.notify = buffer_ref_destroyed;
        wl_resource_add_destroy_listener(buffer, &p.buffer_destroy);
    }
}

static void pending_init(xwm_surface_pending &p)
{
    wl_list_init(&p.frame_callbacks);
    wl_list_init(&p.presentation_feedback);
    wl_list_init(&p.buffer_destroy.link);
}

// Whether a commit of this surface is cached: it is a sub-surface in
// synchronized mode, or a desynchronized one with a synchronized ancestor.
// A sub-surface whose parent is gone is inert, so not synchronized.
static bool surface_synchronized(const xwm_surface_data *d)
{
    while (d && d->subsurface && d->subsurface->parent_res) {
        if (d->subsurface->sync) return true;
        d = surface_data_from_resource(d->subsurface->parent_res);
    }
    return false;
}

// ---------------------------------------------------------------------------
// wl_surface
// ---------------------------------------------------------------------------

static void surface_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void surface_attach(wl_client *, wl_resource *res, wl_resource *buffer, int32_t x, int32_t y)
{
    auto *d = (xwm_surface_data *)wl_resource_get_user_data(res);
    set_buffer(d->pending, buffer);
    d->pending.has_buffer = true;
    d->pending.attach_x   = x;
    d->pending.attach_y   = y;
}

static void add_damage(xwm_surface_pending &p, std::vector<xwm_surface_pending::damage_rect> &list,
                       int32_t x, int32_t y, int32_t w, int32_t h)
{
    if (w <= 0 || h <= 0 || p.damage_overflow) return;
    if (p.damage.size() + p.surface_damage.size() >= XWM_MAX_DAMAGE_RECTS) {
        p.damage_overflow = true;
        p.damage.clear();
        p.surface_damage.clear();
        return;
    }
    list.push_back({x, y, w, h});
}

static void surface_damage(wl_client *, wl_resource *res, int32_t x, int32_t y, int32_t w,
                           int32_t h)
{
    auto *d = (xwm_surface_data *)wl_resource_get_user_data(res);
    add_damage(d->pending, d->pending.surface_damage, x, y, w, h);
}

static void frame_callback_destroyed(wl_resource *cb) { wl_list_remove(wl_resource_get_link(cb)); }

// Every frame request gets its callback, however many come before a commit.
static void surface_frame(wl_client *client, wl_resource *res, uint32_t callback_id)
{
    auto *d  = (xwm_surface_data *)wl_resource_get_user_data(res);
    auto *cb = wl_resource_create(client, &wl_callback_interface, 1, callback_id);
    if (!cb) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(cb, nullptr, nullptr, frame_callback_destroyed);
    wl_list_insert(d->pending.frame_callbacks.prev, wl_resource_get_link(cb));
}

// Send done to every callback in `list` (they destroy themselves).
static void fire_frame_callbacks(struct wl_list *list, uint32_t ms)
{
    wl_resource *cb, *tmp;
    wl_resource_for_each_safe(cb, tmp, list)
    {
        wl_callback_send_done(cb, ms);
        wl_resource_destroy(cb);
    }
}

static void destroy_frame_callbacks(struct wl_list *list)
{
    wl_resource *cb, *tmp;
    wl_resource_for_each_safe(cb, tmp, list) wl_resource_destroy(cb);
}

static void surface_set_opaque_region(wl_client *, wl_resource *, wl_resource *) {}
// The region is copied: the wl_region can be changed or destroyed afterwards.
static void surface_set_input_region(wl_client *, wl_resource *res, wl_resource *region_res)
{
    auto *d              = (xwm_surface_data *)wl_resource_get_user_data(res);
    d->pending.input_set = true;
    d->pending.input_boxes.clear();
    d->pending.input_infinite = region_res == nullptr;
    if (region_res) {
        auto                 *r = (xwm_region_data *)wl_resource_get_user_data(region_res);
        int                   n = 0;
        const pixman_box32_t *b = pixman_region32_rectangles(&r->region, &n);
        d->pending.input_boxes.assign(b, b + n);
    }
}

static bool rects_equal(const std::vector<xwm_region_rect> &a,
                        const std::vector<xwm_region_rect> &b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].x != b[i].x || a[i].y != b[i].y || a[i].w != b[i].w || a[i].h != b[i].h)
            return false;
    return true;
}

bool surface_viewer_input_region(const xwm_surface_data *surf, std::vector<xwm_region_rect> *out)
{
    out->clear();
    if (surf->current.input_infinite) return false;
    // With a viewport the image is in surface units: origin and size.
    if (surf->snapshot_vp) {
        const auto       &vp = surf->snapshot_viewport;
        pixman_region32_t r;
        pixman_region32_init_rects(&r, surf->current.input_boxes.data(),
                                   (int)surf->current.input_boxes.size());
        pixman_region32_translate(&r, -surf->snapshot_origin_x, -surf->snapshot_origin_y);
        pixman_region32_intersect_rect(&r, &r, 0, 0, (unsigned)vp.dst_w, (unsigned)vp.dst_h);
        region_cap(&r);
        int                   n = 0;
        const pixman_box32_t *b = pixman_region32_rectangles(&r, &n);
        for (int i = 0; i < n; ++i)
            out->push_back({b[i].x1, b[i].y1, b[i].x2 - b[i].x1, b[i].y2 - b[i].y1});
        pixman_region32_fini(&r);
        return true;
    }
    const int32_t scale = std::max(surf->snapshot_scale, 1);
    // The scale the viewer shows the image at: like the viewer, 1 if the
    // image isn't a whole number of logical units (its buffer pixels are then
    // its units, and the region is scaled up to match).
    const bool    whole = surf->snapshot_width % scale == 0 && surf->snapshot_height % scale == 0;
    const int32_t shown = whole ? scale : 1;
    const int32_t mul   = scale / shown; // surface units → image units
    // Surface → image coordinates: the image starts at the crop, which is in
    // buffer pixels.
    const int32_t ox = surf->snapshot_crop_x / shown, oy = surf->snapshot_crop_y / shown;
    std::vector<pixman_box32_t> boxes = surf->current.input_boxes;
    for (auto &b : boxes) { // coordinates are within +-2^30: clamp the product
        auto m = [&](int32_t v) {
            return (int32_t)std::clamp<int64_t>((int64_t)v * mul, -REGION_COORD_LIMIT,
                                                REGION_COORD_LIMIT);
        };
        b = {m(b.x1), m(b.y1), m(b.x2), m(b.y2)};
    }
    pixman_region32_t r, clip;
    pixman_region32_init_rects(&r, boxes.data(), (int)boxes.size());
    pixman_region32_translate(&r, -ox, -oy);
    pixman_region32_init_rect(&clip, 0, 0, (unsigned)(surf->snapshot_width / shown),
                              (unsigned)(surf->snapshot_height / shown));
    pixman_region32_intersect(&r, &r, &clip);
    region_cap(&r);
    int                   n = 0;
    const pixman_box32_t *b = pixman_region32_rectangles(&r, &n);
    for (int i = 0; i < n; ++i)
        out->push_back({b[i].x1, b[i].y1, b[i].x2 - b[i].x1, b[i].y2 - b[i].y1});
    pixman_region32_fini(&clip);
    pixman_region32_fini(&r);
    return true;
}

void surface_update_viewer_input(xwm_state *state, xwm_surface_data *surf)
{
    if (!surf->announced || surf->role == XWM_SURFACE_ROLE_CURSOR) return;
    std::vector<xwm_region_rect> rects;
    const bool                   limited = surface_viewer_input_region(surf, &rects);
    const bool                   same    = surf->viewer_input_valid
                                               ? surf->viewer_input_infinite == !limited &&
                                (!limited || rects_equal(surf->viewer_input, rects))
                                               : !limited; // viewers default to the whole surface
    surf->viewer_input_valid             = true;
    surf->viewer_input_infinite          = !limited;
    surf->viewer_input                   = rects;
    if (!same) session_surface_input_region(state, surf);
}

// A toplevel's or xdg_popup's window geometry in image coordinates: false
// if it has none.
static bool surface_viewer_geometry(const xwm_surface_data *s, xwm_surface_geometry *g)
{
    const bool xdg = s->role == XWM_SURFACE_ROLE_TOPLEVEL ||
                     (s->role == XWM_SURFACE_ROLE_POPUP && s->popup_geom_relative);
    if (!xdg || s->wgeom_w <= 0 || s->wgeom_h <= 0) return false;
    int64_t x, y, w, h;
    if (s->snapshot_vp) { // the image is in surface units, from its origin
        x = (int64_t)s->wgeom_x - s->snapshot_origin_x;
        y = (int64_t)s->wgeom_y - s->snapshot_origin_y;
        w = s->wgeom_w;
        h = s->wgeom_h;
    } else {
        // As for input regions: the viewer shows the image at its scale, or
        // at 1 if it isn't a whole number of logical units; the image starts
        // at the crop (buffer pixels).
        const int32_t scale = std::max(s->snapshot_scale, 1);
        const bool    whole = s->snapshot_width % scale == 0 && s->snapshot_height % scale == 0;
        const int32_t shown = whole ? scale : 1;
        const int64_t mul   = scale / shown;
        x                   = (int64_t)s->wgeom_x * mul - s->snapshot_crop_x / shown;
        y                   = (int64_t)s->wgeom_y * mul - s->snapshot_crop_y / shown;
        w                   = (int64_t)s->wgeom_w * mul;
        h                   = (int64_t)s->wgeom_h * mul;
    }
    auto c        = [](int64_t v) { return (int32_t)std::clamp<int64_t>(v, -(1 << 30), 1 << 30); };
    g->surface_id = s->id;
    g->x          = c(x);
    g->y          = c(y);
    g->width      = c(w);
    g->height     = c(h);
    return true;
}

void surface_update_viewer_geometry(xwm_state *state, xwm_surface_data *surf)
{
    xwm_surface_geometry g{};
    if (!surf->announced || !surface_viewer_geometry(surf, &g)) return;
    if (surf->viewer_geom_valid && memcmp(&g, &surf->viewer_geom, sizeof(g)) == 0) return;
    surf->viewer_geom_valid = true;
    surf->viewer_geom       = g;
    session_surface_geometry(state, surf);
}

void surface_update_viewer_size_limits(xwm_state *state, xwm_surface_data *surf)
{
    if (!surf->announced || surf->role != XWM_SURFACE_ROLE_TOPLEVEL) return;
    // Logical units → the viewer's: 1 with a viewport, else as for the
    // window geometry (buffer pixels when the image isn't whole units).
    int64_t mul = 1;
    if (!surf->snapshot_vp) {
        const int32_t scale = std::max(surf->snapshot_scale, 1);
        const bool whole = surf->snapshot_width % scale == 0 && surf->snapshot_height % scale == 0;
        mul              = whole ? 1 : scale;
    }
    auto c = [mul](int32_t v) { return (int32_t)std::min<int64_t>((int64_t)v * mul, 1 << 30); };
    xwm_surface_size_limits       l{surf->id, c(surf->min_w), c(surf->min_h), c(surf->max_w),
                              c(surf->max_h)};
    const xwm_surface_size_limits none{surf->id, 0, 0, 0, 0};
    const xwm_surface_size_limits had = surf->viewer_limits_valid ? surf->viewer_limits : none;
    surf->viewer_limits_valid         = true;
    surf->viewer_limits               = l;
    if (memcmp(&l, &had, sizeof(l)) != 0) session_surface_size_limits(state, surf);
}

static void held_buffer_destroyed(wl_listener *l, void *)
{
    xwm_surface_data *d = wl_container_of(l, d, held_buffer_destroy);
    wl_list_remove(&d->held_buffer_destroy.link);
    d->held_buffer = nullptr;
}

static void release_held_buffer(xwm_surface_data *d)
{
    if (!d->held_buffer) return;
    wl_buffer_send_release(d->held_buffer);
    wl_list_remove(&d->held_buffer_destroy.link);
    d->held_buffer = nullptr;
}

// How a surface with a wp_viewport maps onto its buffer (w x h pixels at
// `scale`): surface point s is at buffer pixel (src + s * src_size / size)
// * scale, `size` being the surface size (the destination, else the source
// size).  The image viewers show is the window geometry within the surface
// (g*, surface units), else the whole surface.
struct vp_map {
    double  sx, sy, sw, sh; // source rect, buffer coordinates / scale
    double  lw, lh;         // surface size
    int32_t scale;
    int32_t gx, gy, gw, gh;                                           // image, surface coordinates
    double  px(double s) const { return (sx + s * sw / lw) * scale; } // surface x → pixel
    double  py(double s) const { return (sy + s * sh / lh) * scale; }
};

// Whether the current state has a viewport that applies to a w x h buffer;
// false without one, or (after posting the error) if it doesn't fit.
static bool surface_viewport_map(xwm_surface_data *d, int32_t w, int32_t h, int32_t scale,
                                 vp_map *m)
{
    const auto &c       = d->current;
    const bool  has_src = c.vp_src_w > 0, has_dst = c.vp_dst_w > 0;
    if ((!has_src && !has_dst) || d->role == XWM_SURFACE_ROLE_CURSOR) return false;
    m->scale        = scale;
    const double bw = (double)w / scale, bh = (double)h / scale;
    if (has_src) {
        m->sx = wl_fixed_to_double(c.vp_src_x);
        m->sy = wl_fixed_to_double(c.vp_src_y);
        m->sw = wl_fixed_to_double(c.vp_src_w);
        m->sh = wl_fixed_to_double(c.vp_src_h);
        if (m->sx + m->sw > bw || m->sy + m->sh > bh) {
            if (d->viewport)
                wl_resource_post_error(d->viewport, WP_VIEWPORT_ERROR_OUT_OF_BUFFER,
                                       "source rectangle extends outside the buffer");
            return false;
        }
        if (!has_dst && (c.vp_src_w % 256 || c.vp_src_h % 256)) {
            if (d->viewport)
                wl_resource_post_error(d->viewport, WP_VIEWPORT_ERROR_BAD_SIZE,
                                       "source size isn't integer and no destination is set");
            return false;
        }
    } else {
        m->sx = m->sy = 0;
        m->sw         = bw;
        m->sh         = bh;
    }
    m->lw = has_dst ? c.vp_dst_w : std::floor(m->sw);
    m->lh = has_dst ? c.vp_dst_h : std::floor(m->sh);
    if (m->lw < 1 || m->lh < 1) return false;
    const auto iw = (int32_t)m->lw, ih = (int32_t)m->lh;
    m->gx = m->gy = 0;
    m->gw         = iw;
    m->gh         = ih;
    if (d->wgeom_w > 0 && d->wgeom_h > 0) {
        const int32_t gx = std::clamp(d->wgeom_x, 0, iw), gy = std::clamp(d->wgeom_y, 0, ih);
        const int32_t gw = (int32_t)std::min<int64_t>(d->wgeom_w, iw - gx);
        const int32_t gh = (int32_t)std::min<int64_t>(d->wgeom_h, ih - gy);
        if (gw > 0 && gh > 0) {
            m->gx = gx;
            m->gy = gy;
            m->gw = gw;
            m->gh = gh;
        }
    }
    return true;
}

// Record the viewport the snapshot is shown with (`m`, or none); true if it
// changed.
static bool set_snapshot_viewport(xwm_surface_data *d, const vp_map *m)
{
    xwm_surface_viewport v{};
    v.surface_id = d->id;
    if (m) {
        const double x1 = m->px(m->gx), y1 = m->py(m->gy);
        v.src_x = wl_fixed_from_double(x1);
        v.src_y = wl_fixed_from_double(y1);
        v.src_w = wl_fixed_from_double(m->px(m->gx + m->gw) - x1);
        v.src_h = wl_fixed_from_double(m->py(m->gy + m->gh) - y1);
        v.dst_w = m->gw;
        v.dst_h = m->gh;
        // Viewers without viewports show the whole buffer at scale 1
        d->vp_kx = m->lw / (m->sw * m->scale);
        d->vp_ky = m->lh / (m->sh * m->scale);
        d->vp_ox = -m->sx * m->lw / m->sw;
        d->vp_oy = -m->sy * m->lh / m->sh;
    }
    const bool changed =
        (bool)m != d->snapshot_vp || memcmp(&v, &d->snapshot_viewport, sizeof(v)) != 0;
    d->snapshot_vp       = m != nullptr;
    d->snapshot_viewport = v;
    d->snapshot_origin_x = m ? m->gx : 0;
    d->snapshot_origin_y = m ? m->gy : 0;
    return changed;
}

// The image moved within the surface (crop, scale or viewport): popups
// placed on it follow.
static void children_follow(xwm_surface_data *d)
{
    if (!d->state) return;
    // Its own image's position in its parent's moves with it too (see
    // surface_popup_viewer_pos)
    if (d->role == XWM_SURFACE_ROLE_POPUP && d->announced) session_popup_moved(d->state, d);
    xwm_surface_data *child;
    wl_list_for_each(child, &d->state->surfaces, link)
    {
        if (child->popup_parent == d->id && child->announced &&
            child->role == XWM_SURFACE_ROLE_POPUP)
            xdg_shell_popup_parent_moved(d->state, child);
    }
}

// Withdraw descendants first. Sub-surfaces keep their own committed content
// while an ancestor is hidden. Only the surface detaching its buffer loses it.
static void surface_unmap(xwm_surface_data *root)
{
    auto *state = root->state;
    if (root->announced) {
        std::unordered_multimap<uint32_t, xwm_surface_data *> children;
        xwm_surface_data                                     *s;
        wl_list_for_each(s, &state->surfaces, link)
        {
            if (s->announced && s->popup_parent) children.emplace(s->popup_parent, s);
        }
        std::vector<xwm_surface_data *> tree{root};
        root->announced = false;
        for (size_t i = 0; i < tree.size(); ++i) {
            auto range = children.equal_range(tree[i]->id);
            for (auto it = range.first; it != range.second; ++it) {
                auto *child = it->second;
                if (!child->announced) continue;
                child->announced = false;
                tree.push_back(child);
            }
        }
        for (auto it = tree.rbegin(); it != tree.rend(); ++it) {
            auto *surf = *it;
            if (surf != root && surf->xdg_surface_res) xdg_shell_popup_done(state, surf->id);
            if (surf->entered) output_set_entered(state, surf->self, false);
            surf->entered = false;
            seat_surface_unmapped(state, surf->self, surf->id);
            session_surface_removed(state, surf->id);
        }
    }
    release_held_buffer(root);
    std::vector<uint8_t>().swap(root->snapshot);
    root->snapshot_width = root->snapshot_height = 0;
    root->snapshot_crop_x = root->snapshot_crop_y = 0;
    set_snapshot_viewport(root, nullptr);
    if (state && state->cursor_surface == root->self) session_send_cursor(state, nullptr, 0, 0);
    if (root->xdg_surface_res) xdg_shell_surface_unmapped(root);
}

// Make `st` (the pending state, or a synchronized sub-surface's cache) the
// surface's current state, and show it.
static void surface_apply(xwm_surface_data *d, xwm_surface_pending &st)
{
    wl_resource *res    = d->self;
    const bool   detach = st.has_buffer && !st.buffer;
    if (st.buffer && d->xdg_surface_res && !xdg_shell_buffer_allowed(d->xdg_surface_res)) return;

    // Feedback for content this commit replaces before it was shown is
    // discarded; this commit's waits for the next tick.
    presentation_commit(&st.presentation_feedback, &d->current.presentation_feedback,
                        st.has_buffer);

    // Release previous current buffer before overwriting
    if (d->current.buffer && st.has_buffer) { wl_buffer_send_release(d->current.buffer); }

    // Promote pending → current
    if (st.has_buffer) {
        set_buffer(d->current, st.buffer);
        d->current.attach_x   = st.attach_x;
        d->current.attach_y   = st.attach_y;
        d->current.has_buffer = true;
        st.has_buffer         = false;
        set_buffer(st, nullptr);
    }
    d->current.damage          = std::move(st.damage);
    d->current.surface_damage  = std::move(st.surface_damage);
    d->current.damage_overflow = st.damage_overflow;
    st.damage.clear();
    st.surface_damage.clear();
    st.damage_overflow          = false;
    d->current.buffer_scale     = st.buffer_scale;
    d->current.buffer_transform = st.buffer_transform;
    d->current.vp_src_x         = st.vp_src_x;
    d->current.vp_src_y         = st.vp_src_y;
    d->current.vp_src_w         = st.vp_src_w;
    d->current.vp_src_h         = st.vp_src_h;
    d->current.vp_dst_w         = st.vp_dst_w;
    d->current.vp_dst_h         = st.vp_dst_h;
    if (st.input_set) {
        d->current.input_infinite = st.input_infinite;
        d->current.input_boxes    = std::move(st.input_boxes);
        st.input_set              = false;
        st.input_boxes.clear();
    }

    // The window geometry and size limits set since the last commit.
    if (d->xdg_surface_res) xdg_shell_apply_pending(d->xdg_surface_res);

    if (detach && !d->snapshot.empty()) surface_unmap(d);

    // This commit's frame callbacks join any not yet fired by the tick.
    wl_list_insert_list(d->current.frame_callbacks.prev, &st.frame_callbacks);
    wl_list_init(&st.frame_callbacks);

    // Read pixel snapshot from the committed buffer.  Only a newly attached
    // buffer changes the content; a commit without one (e.g. just to request
    // a frame callback) has nothing to send.
    bool              new_content = false;
    pixman_region32_t damage;
    pixman_region32_init(&damage);
    if (d->current.buffer) {
        struct wl_shm_buffer *shm = wl_shm_buffer_get(d->current.buffer);
        if (shm) {
            int32_t  w      = wl_shm_buffer_get_width(shm);
            int32_t  h      = wl_shm_buffer_get_height(shm);
            uint32_t fmt    = wl_shm_buffer_get_format(shm);
            int32_t  stride = wl_shm_buffer_get_stride(shm);

            // Crop to the window geometry if set.  The geometry is in surface
            // (logical) coordinates; the buffer has `scale` pixels per unit.
            // With a viewport the whole buffer is kept (viewers crop and
            // scale it), and the snapshot's own scale is 1.
            const int32_t bscale = std::max(d->current.buffer_scale, 1);
            vp_map        vm{};
            const bool    vp    = surface_viewport_map(d, w, h, bscale, &vm);
            const int32_t scale = vp ? 1 : bscale;
            int32_t       cx = 0, cy = 0, cw = w, ch = h;
            if (!vp && d->wgeom_w > 0 && d->wgeom_h > 0) {
                int64_t g64x = std::max<int64_t>((int64_t)d->wgeom_x * scale, 0);
                int64_t g64y = std::max<int64_t>((int64_t)d->wgeom_y * scale, 0);
                int32_t gx   = (int32_t)std::min<int64_t>(g64x, w);
                int32_t gy   = (int32_t)std::min<int64_t>(g64y, h);
                int32_t gw   = (int32_t)std::min<int64_t>((int64_t)d->wgeom_w * scale, w - gx);
                int32_t gh   = (int32_t)std::min<int64_t>((int64_t)d->wgeom_h * scale, h - gy);
                if (gw > 0 && gh > 0) {
                    cx = gx;
                    cy = gy;
                    cw = gw;
                    ch = gh;
                }
            }

            // Anything that changes the frame's shape needs a full update.
            const bool vp_changed = set_snapshot_viewport(d, vp ? &vm : nullptr);
            const bool reshaped   = d->snapshot.empty() || cw != d->snapshot_width ||
                                  ch != d->snapshot_height || fmt != d->snapshot_format ||
                                  cx != d->snapshot_crop_x || cy != d->snapshot_crop_y ||
                                  scale != d->snapshot_scale;

            // Damage in snapshot coordinates.  Full damage when the shape
            // changed, the client sent too many rects or none at all (not
            // trusting an undamaged new buffer), or a buffer transform we
            // don't map damage through is in effect.
            const auto &cur  = d->current;
            const bool  full = reshaped || cur.damage_overflow ||
                              (cur.damage.empty() && cur.surface_damage.empty()) ||
                              cur.buffer_transform != WL_OUTPUT_TRANSFORM_NORMAL ||
                              cur.buffer_scale < 1;
            if (full) {
                pixman_region32_init_rect(&damage, 0, 0, (unsigned)cw, (unsigned)ch);
            } else {
                // Clip each rect to the snapshot in 64-bit arithmetic: client
                // coordinates are arbitrary int32 and may not survive scaling
                // or the crop offset in 32 bits.
                auto add = [&](int64_t rx, int64_t ry, int64_t rw, int64_t rh) {
                    int64_t x1 = std::max<int64_t>(rx - cx, 0);
                    int64_t y1 = std::max<int64_t>(ry - cy, 0);
                    int64_t x2 = std::min<int64_t>(rx - cx + rw, cw);
                    int64_t y2 = std::min<int64_t>(ry - cy + rh, ch);
                    if (x2 > x1 && y2 > y1)
                        pixman_region32_union_rect(&damage, &damage, (int)x1, (int)y1,
                                                   (unsigned)(x2 - x1), (unsigned)(y2 - y1));
                };
                for (const auto &r : cur.damage) add(r.x, r.y, r.w, r.h);
                // Surface coordinates -> buffer coordinates
                const int64_t sc = cur.buffer_scale;
                for (const auto &r : cur.surface_damage) {
                    if (vp) {
                        // Rounded out, in doubles (client values are int32)
                        const double x1 = std::floor(vm.px(r.x)), y1 = std::floor(vm.py(r.y));
                        const double x2 = std::ceil(vm.px((double)r.x + r.w));
                        const double y2 = std::ceil(vm.py((double)r.y + r.h));
                        auto cl = [](double v) { return (int64_t)std::clamp(v, -1e15, 1e15); };
                        add(cl(x1), cl(y1), cl(x2 - x1), cl(y2 - y1));
                    } else {
                        add((int64_t)r.x * sc, (int64_t)r.y * sc, (int64_t)r.w * sc,
                            (int64_t)r.h * sc);
                    }
                }
            }

            // Copy what changed into the snapshot, dropping any row padding in
            // the client's buffer so it stays tightly packed.  Undamaged
            // pixels are the client's promise to be unchanged, so only the
            // damage is read (a full copy when the shape changed or the
            // damage can't be trusted).
            const size_t row = (size_t)cw * 4;
            d->snapshot.resize(row * (size_t)ch);
            wl_shm_buffer_begin_access(shm);
            const uint8_t        *src   = (const uint8_t *)wl_shm_buffer_get_data(shm);
            int                   nbox  = 0;
            const pixman_box32_t *boxes = pixman_region32_rectangles(&damage, &nbox);
            for (int i = 0; i < nbox; ++i) {
                const pixman_box32_t &b     = boxes[i];
                const size_t          bytes = (size_t)(b.x2 - b.x1) * 4;
                for (int32_t y = b.y1; y < b.y2; ++y)
                    memcpy(d->snapshot.data() + (size_t)y * row + (size_t)b.x1 * 4,
                           src + (ptrdiff_t)(cy + y) * stride + (ptrdiff_t)(cx + b.x1) * 4, bytes);
            }
            wl_shm_buffer_end_access(shm);

            d->snapshot_width     = cw;
            d->snapshot_height    = ch;
            d->snapshot_format    = fmt;
            const bool crop_moved = cx != d->snapshot_crop_x || cy != d->snapshot_crop_y ||
                                    scale != d->snapshot_scale || vp_changed;
            d->snapshot_crop_x = cx;
            d->snapshot_crop_y = cy;
            d->snapshot_scale  = scale;
            if (vp_changed && d->announced && d->state) session_surface_viewport(d->state, d);
            if (crop_moved) children_follow(d);
            new_content = true;

            // We have our copy: release the buffer back to the client now,
            // or (XWM_HOLD_BUFFERS) when the next one replaces it.
            release_held_buffer(d);
            if (d->state && d->state->hold_buffers) {
                d->held_buffer                = d->current.buffer;
                d->held_buffer_destroy.notify = held_buffer_destroyed;
                wl_resource_add_destroy_listener(d->held_buffer, &d->held_buffer_destroy);
            } else {
                wl_buffer_send_release(d->current.buffer);
            }
            set_buffer(d->current, nullptr);
        }
    }

    // A viewport or window geometry change without a new buffer: a viewport
    // surface's snapshot is its whole buffer, so viewers just show another
    // part of it.  (A viewport set on a surface whose snapshot is cropped
    // shows with its next buffer.)
    if (!new_content && d->snapshot_vp) {
        vp_map     vm{};
        const bool vp = surface_viewport_map(d, d->snapshot_width, d->snapshot_height,
                                             std::max(d->current.buffer_scale, 1), &vm);
        if (set_snapshot_viewport(d, vp ? &vm : nullptr)) {
            if (d->announced && d->state) session_surface_viewport(d->state, d);
            children_follow(d);
        }
    }

    // A buffer scale change without a new buffer: the pixels we have are now
    // shown at the new scale (the buffer itself was already released).
    // Resend them; children positions depend on the scale too.
    if (!new_content && !d->snapshot.empty() && !d->snapshot_vp) {
        const int32_t scale = std::max(d->current.buffer_scale, 1);
        if (scale != d->snapshot_scale) {
            d->snapshot_scale = scale;
            new_content       = true;
            pixman_region32_fini(&damage);
            pixman_region32_init_rect(&damage, 0, 0, (unsigned)d->snapshot_width,
                                      (unsigned)d->snapshot_height);
            children_follow(d);
        }
    }

    // Sub-surface positions set since the parent's last commit take effect.
    for (auto *sub : d->child_subsurfaces) {
        if (!sub->position_pending || !sub->surface_res) continue;
        sub->position_pending = false;
        auto *child           = surface_data_from_resource(sub->surface_res);
        if (!child) continue;
        if (child->popup_x == sub->pending_x && child->popup_y == sub->pending_y) continue;
        child->popup_x = sub->pending_x;
        child->popup_y = sub->pending_y;
        if (child->announced && d->state) session_popup_moved(d->state, child);
    }

    // Sub-surface stacking changed since the parent's last commit
    if (d->stack_pending != d->stack) {
        d->stack     = d->stack_pending;
        d->restacked = true;
        if (d->state) session_surface_stack(d->state, d);
    }

    // The input region (in image coordinates) may have changed with the
    // region itself, the crop, the scale or the size.  Sent before the
    // frame, so the viewer never shows new content with an old region.  (A
    // surface announced by this commit gets it right after SURFACE_NEW.)
    if (d->state) surface_update_viewer_input(d->state, d);
    // Likewise its window geometry (which the viewer's real window takes
    // with the frame).
    if (d->state) surface_update_viewer_geometry(d->state, d);
    // And its size limits (applied with the geometry, above).
    if (d->state) surface_update_viewer_size_limits(d->state, d);

    // Broadcast the new snapshot to all attached viewers.
    // Cursor surfaces are sent as XWM_MSG_CURSOR, not as regular frames.
    if (d->state && new_content && !d->snapshot.empty()) {
        if (d->state->cursor_surface == res)
            session_send_cursor(d->state, d, d->state->cursor_hotspot_x,
                                d->state->cursor_hotspot_y);
        else if (pixman_region32_not_empty(&damage))
            session_broadcast_frame(d->state, d, &damage);
    }
    pixman_region32_fini(&damage);
    // A remapping toplevel gets its configure on the next empty commit.
    if (!detach && d->xdg_surface_res) xdg_shell_surface_committed(d->xdg_surface_res);

    // The 60Hz timer fires the callbacks; without it (early startup), now.
    if (!(d->state && d->state->frame_timer)) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        fire_frame_callbacks(&d->current.frame_callbacks,
                             (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u));
        presentation_present(&d->current.presentation_feedback, ts, 0, 0);
    }
}

// A commit while synchronized: the pending state is added to the cache, to
// be applied with the parent's state.
static void cache_pending(xwm_surface_data *d)
{
    auto &p = d->pending, &c = d->cached;
    presentation_commit(&p.presentation_feedback, &c.presentation_feedback, p.has_buffer);
    if (p.has_buffer) {
        // A cached buffer replaced before it was shown goes back at once.
        if (c.has_buffer && c.buffer && c.buffer != p.buffer) wl_buffer_send_release(c.buffer);
        set_buffer(c, p.buffer);
        c.has_buffer = true;
        c.attach_x   = p.attach_x;
        c.attach_y   = p.attach_y;
        set_buffer(p, nullptr);
        p.has_buffer = false;
    }
    // Damage adds up (in each list's own coordinate space).
    auto add = [&c](std::vector<xwm_surface_pending::damage_rect> &to,
                    std::vector<xwm_surface_pending::damage_rect> &from) {
        if (to.size() + from.size() > XWM_MAX_DAMAGE_RECTS) {
            c.damage_overflow = true;
            to.clear();
        } else if (!c.damage_overflow) {
            to.insert(to.end(), from.begin(), from.end());
        }
        from.clear();
    };
    c.damage_overflow = c.damage_overflow || p.damage_overflow;
    add(c.damage, p.damage);
    add(c.surface_damage, p.surface_damage);
    p.damage_overflow  = false;
    c.buffer_scale     = p.buffer_scale;
    c.buffer_transform = p.buffer_transform;
    c.vp_src_x         = p.vp_src_x;
    c.vp_src_y         = p.vp_src_y;
    c.vp_src_w         = p.vp_src_w;
    c.vp_src_h         = p.vp_src_h;
    c.vp_dst_w         = p.vp_dst_w;
    c.vp_dst_h         = p.vp_dst_h;
    if (p.input_set) {
        c.input_set      = true;
        c.input_infinite = p.input_infinite;
        c.input_boxes    = std::move(p.input_boxes);
        p.input_set      = false;
        p.input_boxes.clear();
    }
    wl_list_insert_list(c.frame_callbacks.prev, &p.frame_callbacks);
    wl_list_init(&p.frame_callbacks);
    d->has_cache = true;
}

// Apply a state, then the caches of synchronized sub-surfaces below it
// (their state is applied with their parent's).  Iterative: a client can
// nest sub-surfaces deeply.
static void surface_apply_tree(xwm_surface_data *root, xwm_surface_pending &src)
{
    std::vector<std::pair<xwm_surface_data *, xwm_surface_pending *>> todo{{root, &src}};
    while (!todo.empty()) {
        auto [d, state] = todo.back();
        todo.pop_back();
        const bool was_visible = d->announced;
        if (state) surface_apply(d, *state);
        // A newly visible parent also maps children with retained content.
        // Apply any synchronized commit first, especially a cached detach.
        if (d->subsurface && !d->announced && !d->snapshot.empty())
            session_broadcast_frame(d->state, d, nullptr);
        const bool mapped = !was_visible && d->announced;
        if (mapped && !d->entered) {
            d->entered = true;
            output_set_entered(d->state, d->self, true);
        }
        // Reversed, so siblings are applied in creation order
        auto &kids = d->child_subsurfaces;
        for (auto it = kids.rbegin(); it != kids.rend(); ++it) {
            auto *sub   = *it;
            auto *child = sub->surface_res ? surface_data_from_resource(sub->surface_res) : nullptr;
            if (!child) continue;
            if (state && child->has_cache) {
                child->has_cache = false;
                todo.emplace_back(child, &child->cached);
            } else if (mapped) {
                todo.emplace_back(child, nullptr);
            }
        }
    }
}

static void surface_commit(wl_client *, wl_resource *res)
{
    auto *d = (xwm_surface_data *)wl_resource_get_user_data(res);
    if (surface_synchronized(d)) {
        cache_pending(d);
        return;
    }
    // Desynchronized with a cache left from synchronized mode: the pending
    // state is added to it and applied as a whole.
    if (d->has_cache) {
        cache_pending(d);
        d->has_cache = false;
        surface_apply_tree(d, d->cached);
        return;
    }
    surface_apply_tree(d, d->pending);
}

static void surface_set_buffer_transform(wl_client *, wl_resource *res, int32_t transform)
{
    auto *d                     = (xwm_surface_data *)wl_resource_get_user_data(res);
    d->pending.buffer_transform = transform;
}
static void surface_set_buffer_scale(wl_client *, wl_resource *res, int32_t scale)
{
    if (scale < 1) {
        wl_resource_post_error(res, WL_SURFACE_ERROR_INVALID_SCALE, "buffer scale must be >= 1");
        return;
    }
    auto *d                 = (xwm_surface_data *)wl_resource_get_user_data(res);
    d->pending.buffer_scale = scale;
}
static void surface_damage_buffer(wl_client *, wl_resource *res, int32_t x, int32_t y, int32_t w,
                                  int32_t h)
{
    auto *d = (xwm_surface_data *)wl_resource_get_user_data(res);
    add_damage(d->pending, d->pending.damage, x, y, w, h);
}

// wl_surface version 5: offset replaces the x,y args on attach
static void surface_offset(wl_client *, wl_resource *res, int32_t x, int32_t y)
{
    auto *d             = (xwm_surface_data *)wl_resource_get_user_data(res);
    d->pending.attach_x = x;
    d->pending.attach_y = y;
}

void surface_resource_destroy(wl_resource *res)
{
    auto *d = (xwm_surface_data *)wl_resource_get_user_data(res);
    if (!d) return;

    XWM_LOG_DEBUG << "compositor: surface_destroy role=" << d->role << " id=" << d->id << std::endl;
    if (d->xdg_surface_res) xdg_shell_surface_destroyed(d->xdg_surface_res);

    if (d->state) {
        // Only send SURFACE_DEL if still announced — popup cleanup in
        // popup_resource_destroy already sends it and clears announced.
        if (d->announced) session_surface_removed(d->state, d->id);
        // Clear stale cursor reference so pointer_set_cursor doesn't touch freed memory
        if (d->state->cursor_surface == res) d->state->cursor_surface = nullptr;
        wl_list_remove(&d->link);
        d->state->surfaces_by_id.erase(d->id);
    }
    if (d->subsurface) d->subsurface->surface_res = nullptr;
    if (d->viewport) viewport_surface_destroyed(d->viewport);
    if (d->fractional_scale) fractional_scale_surface_destroyed(d->fractional_scale);
    for (auto *sub : d->child_subsurfaces) sub->parent_res = nullptr;
    for (auto *p : {&d->pending, &d->cached, &d->current}) {
        destroy_frame_callbacks(&p->frame_callbacks);
        presentation_discard(&p->presentation_feedback);
        set_buffer(*p, nullptr);
    }
    release_held_buffer(d);

    delete d;
}

static const struct wl_surface_interface surface_implementation = {
    .destroy              = surface_destroy,
    .attach               = surface_attach,
    .damage               = surface_damage,
    .frame                = surface_frame,
    .set_opaque_region    = surface_set_opaque_region,
    .set_input_region     = surface_set_input_region,
    .commit               = surface_commit,
    .set_buffer_transform = surface_set_buffer_transform,
    .set_buffer_scale     = surface_set_buffer_scale,
    .damage_buffer        = surface_damage_buffer,
    .offset               = surface_offset,
};

void surface_popup_image_offset(xwm_state *state, const xwm_surface_data *surf, int64_t *dx,
                                int64_t *dy)
{
    *dx = *dy                = 0;
    xwm_surface_data *parent = compositor_surface(state, surf->popup_parent);
    if (!parent) return;
    // To the parent's surface coordinates, then to its image's origin (the
    // crop, in buffer pixels).  The crop isn't always the geometry origin:
    // it is clamped into the buffer.
    if (surf->popup_geom_relative && parent->wgeom_w > 0 && parent->wgeom_h > 0) {
        *dx += parent->wgeom_x;
        *dy += parent->wgeom_y;
    }
    if (parent->snapshot_vp) {
        *dx -= parent->snapshot_origin_x;
        *dy -= parent->snapshot_origin_y;
        return;
    }
    const int32_t scale = std::max(parent->snapshot_scale, 1);
    *dx -= parent->snapshot_crop_x / scale;
    *dy -= parent->snapshot_crop_y / scale;
}

void surface_from_image(const xwm_surface_data *s, bool viewports, wl_fixed_t *x, wl_fixed_t *y)
{
    if (s->snapshot_vp && viewports) {
        *x += wl_fixed_from_int(s->snapshot_origin_x);
        *y += wl_fixed_from_int(s->snapshot_origin_y);
    } else if (s->snapshot_vp) {
        *x = wl_fixed_from_double(s->vp_ox + wl_fixed_to_double(*x) * s->vp_kx);
        *y = wl_fixed_from_double(s->vp_oy + wl_fixed_to_double(*y) * s->vp_ky);
    } else {
        // The viewer shows the snapshot cropped to the window geometry, as
        // clamped into the buffer: the image starts at the crop (which a
        // geometry reaching outside the buffer doesn't move).
        const int32_t scale = std::max(s->snapshot_scale, 1);
        *x += wl_fixed_from_int(s->snapshot_crop_x / scale);
        *y += wl_fixed_from_int(s->snapshot_crop_y / scale);
    }
}

void surface_popup_viewer_pos(xwm_state *state, const xwm_surface_data *surf, int32_t *x,
                              int32_t *y)
{
    int64_t dx, dy;
    surface_popup_image_offset(state, surf, &dx, &dy);
    // popup_x/y place an xdg_popup's window geometry (a sub-surface's
    // surface): its image starts at its crop (or viewport origin), which
    // isn't the geometry's origin when the geometry reaches outside the
    // buffer (sub-surfaces around it).
    if (surf->popup_geom_relative && surf->wgeom_w > 0 && surf->wgeom_h > 0) {
        dx -= surf->wgeom_x;
        dy -= surf->wgeom_y;
    }
    if (surf->snapshot_vp) {
        dx += surf->snapshot_origin_x;
        dy += surf->snapshot_origin_y;
    } else {
        const int32_t scale = std::max(surf->snapshot_scale, 1);
        dx += surf->snapshot_crop_x / scale;
        dy += surf->snapshot_crop_y / scale;
    }
    *x = (int32_t)std::clamp<int64_t>((int64_t)surf->popup_x + dx, INT32_MIN, INT32_MAX);
    *y = (int32_t)std::clamp<int64_t>((int64_t)surf->popup_y + dy, INT32_MIN, INT32_MAX);
}

xwm_surface_data *surface_data_from_resource(struct wl_resource *surface_res)
{
    return (xwm_surface_data *)wl_resource_get_user_data(surface_res);
}

// ---------------------------------------------------------------------------
// wl_compositor
// ---------------------------------------------------------------------------

xwm_surface_data *compositor_surface(const xwm_state *state, uint32_t id)
{
    auto it = state->surfaces_by_id.find(id);
    return it == state->surfaces_by_id.end() ? nullptr : it->second;
}

static void compositor_create_surface(wl_client *client, wl_resource *res, uint32_t id)
{
    xwm_state *state = (xwm_state *)wl_resource_get_user_data(res);

    auto *d  = new xwm_surface_data{};
    d->state = state;
    d->id    = state->next_surface_id++;
    wl_list_insert(&state->surfaces, &d->link);
    state->surfaces_by_id[d->id] = d;
    pending_init(d->pending);
    pending_init(d->cached);
    pending_init(d->current);

    uint32_t ver         = std::min((uint32_t)wl_resource_get_version(res), 5U);
    auto    *surface_res = wl_resource_create(client, &wl_surface_interface, ver, id);
    wl_resource_set_implementation(surface_res, &surface_implementation, d,
                                   surface_resource_destroy);
    d->self = surface_res;

    XWM_LOG_DEBUG << "compositor: create_surface" << std::endl;
}

static void compositor_create_region(wl_client *client, wl_resource * /*res*/, uint32_t id)
{
    auto *d = new xwm_region_data;
    pixman_region32_init(&d->region);
    auto *r = wl_resource_create(client, &wl_region_interface, 1, id);
    wl_resource_set_implementation(r, &region_implementation, d, [](wl_resource *r2) {
        auto *rd = (xwm_region_data *)wl_resource_get_user_data(r2);
        pixman_region32_fini(&rd->region);
        delete rd;
    });
}

static const struct wl_compositor_interface compositor_implementation = {
    .create_surface = compositor_create_surface,
    .create_region  = compositor_create_region,
};

static void subsurface_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

// Double-buffered: takes effect on the parent's next commit.
static void subsurface_set_position(wl_client *, wl_resource *res, int32_t x, int32_t y)
{
    auto *d             = (xwm_subsurface_data *)wl_resource_get_user_data(res);
    d->position_pending = true;
    d->pending_x        = x;
    d->pending_y        = y;
}

// place_above/place_below: move the sub-surface right above or below a
// sibling or the parent in the parent's pending stacking order.
static void subsurface_restack(wl_resource *res, wl_resource *sibling, bool above)
{
    auto *sub    = (xwm_subsurface_data *)wl_resource_get_user_data(res);
    auto *parent = sub->parent_res ? surface_data_from_resource(sub->parent_res) : nullptr;
    if (!parent || !sub->surface_res) return; // inert
    auto                *sib_d = sibling ? surface_data_from_resource(sibling) : nullptr;
    xwm_subsurface_data *ref;
    if (sib_d == parent) {
        ref = nullptr;
    } else if (sib_d && sib_d->subsurface && sib_d->subsurface != sub &&
               sib_d->subsurface->parent_res == sub->parent_res) {
        ref = sib_d->subsurface;
    } else {
        wl_resource_post_error(res, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                               "%s is neither the parent nor a sibling",
                               above ? "place_above" : "place_below");
        return;
    }
    auto &st = parent->stack_pending;
    st.erase(std::remove(st.begin(), st.end(), sub), st.end());
    auto at = std::find(st.begin(), st.end(), ref);
    st.insert(above ? at + 1 : at, sub);
}
static void subsurface_place_above(wl_client *, wl_resource *res, wl_resource *sibling)
{
    subsurface_restack(res, sibling, true);
}
static void subsurface_place_below(wl_client *, wl_resource *res, wl_resource *sibling)
{
    subsurface_restack(res, sibling, false);
}

std::vector<uint32_t> surface_stack_ids(const xwm_surface_data *surf)
{
    std::vector<uint32_t> ids;
    for (auto *sub : surf->stack) {
        if (ids.size() >= XWM_MAX_STACK_ENTRIES) break;
        if (!sub) {
            ids.push_back(surf->id);
        } else if (auto *c =
                       sub->surface_res ? surface_data_from_resource(sub->surface_res) : nullptr) {
            ids.push_back(c->id);
        }
    }
    return ids;
}
static void subsurface_set_sync(wl_client *, wl_resource *res)
{
    ((xwm_subsurface_data *)wl_resource_get_user_data(res))->sync = true;
}
// Cached state stays until the surface's next commit (or its parent's, if
// an ancestor is still synchronized).
static void subsurface_set_desync(wl_client *, wl_resource *res)
{
    ((xwm_subsurface_data *)wl_resource_get_user_data(res))->sync = false;
}

// The surface loses its role: it is unmapped (viewers drop it) and can be
// given a role again.
static void subsurface_resource_destroy(wl_resource *res)
{
    auto *d = (xwm_subsurface_data *)wl_resource_get_user_data(res);
    if (auto *surf = d->surface_res ? surface_data_from_resource(d->surface_res) : nullptr) {
        surf->subsurface = nullptr;
        if (surf->announced && surf->state) session_surface_removed(surf->state, surf->id);
        surf->announced    = false;
        surf->role         = XWM_SURFACE_ROLE_NONE;
        surf->popup_parent = 0;
        surf->popup_x = surf->popup_y = 0;
        // Its cached state is applied (frame callbacks fire, buffers go
        // back); with no role nothing is shown.
        if (surf->has_cache) {
            surf->has_cache = false;
            surface_apply_tree(surf, surf->cached);
        }
    }
    if (auto *parent = d->parent_res ? surface_data_from_resource(d->parent_res) : nullptr) {
        for (auto *list : {&parent->child_subsurfaces, &parent->stack, &parent->stack_pending})
            list->erase(std::remove(list->begin(), list->end(), d), list->end());
    }
    delete d;
}

static const struct wl_subsurface_interface subsurface_implementation = {
    .destroy      = subsurface_destroy,
    .set_position = subsurface_set_position,
    .place_above  = subsurface_place_above,
    .place_below  = subsurface_place_below,
    .set_sync     = subsurface_set_sync,
    .set_desync   = subsurface_set_desync,
};

static void subcompositor_get_subsurface(wl_client *client, wl_resource *res, uint32_t id,
                                         wl_resource *surface, wl_resource *parent)
{
    if (!surface || !parent) {
        wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                               "surface and parent must be valid");
        return;
    }
    if (wl_resource_get_client(surface) != client || wl_resource_get_client(parent) != client) {
        wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                               "surface and parent must belong to the same client");
        return;
    }

    auto *surf_d = surface_data_from_resource(surface);
    if (!surf_d || surf_d->role != XWM_SURFACE_ROLE_NONE || surf_d->xdg_surface_res) {
        wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                               "surface already has a role");
        return;
    }
    // The parent may be neither the surface itself nor one of its
    // descendants (that would make a cycle).
    for (auto *p = surface_data_from_resource(parent); p;) {
        if (p == surf_d) {
            wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                                   "parent is the surface itself or one of its sub-surfaces");
            return;
        }
        p = p->subsurface && p->subsurface->parent_res
                ? surface_data_from_resource(p->subsurface->parent_res)
                : nullptr;
    }

    auto *sub           = new xwm_subsurface_data{};
    sub->surface_res    = surface;
    sub->parent_res     = parent;
    sub->subsurface_res = wl_resource_create(client, &wl_subsurface_interface, 1, id);
    wl_resource_set_implementation(sub->subsurface_res, &subsurface_implementation, sub,
                                   subsurface_resource_destroy);

    auto *parent_d     = surface_data_from_resource(parent);
    surf_d->subsurface = sub;
    parent_d->child_subsurfaces.push_back(sub);
    // A new sub-surface goes on top, at once (not on the parent's commit)
    parent_d->stack.push_back(sub);
    parent_d->stack_pending.push_back(sub);
    if (parent_d->restacked && parent_d->state) session_surface_stack(parent_d->state, parent_d);

    surf_d->role                = XWM_SURFACE_ROLE_POPUP;
    surf_d->popup_geom_relative = false;
    surf_d->popup_parent        = parent_d->id;
    surf_d->popup_x             = 0;
    surf_d->popup_y             = 0;
}

static const struct wl_subcompositor_interface subcompositor_implementation = {
    .destroy        = [](wl_client *, wl_resource *resource) { wl_resource_destroy(resource); },
    .get_subsurface = subcompositor_get_subsurface,
};

static void subcompositor_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    uint32_t v   = std::min(version, 1u);
    auto    *res = wl_resource_create(client, &wl_subcompositor_interface, v, id);
    wl_resource_set_implementation(res, &subcompositor_implementation, nullptr, nullptr);
}

struct client_destroy_listener {
    struct wl_listener listener;
    xwm_state         *state;
};

static void on_client_destroy(struct wl_listener *listener, void * /*data*/)
{
    client_destroy_listener *cdl = wl_container_of(listener, cdl, listener);
    XWM_LOG_DEBUG << "compositor: client disconnected\n";
    // Surfaces owned by this client are destroyed by libwayland automatically;
    // their surface_resource_destroy callbacks will fire and clean up.
    delete cdl;
}

static void compositor_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    // Pass state as user data so create_surface can access the surface list.
    // No per-bind allocation; destructor is null.
    uint32_t v   = std::min(version, 5U);
    auto    *res = wl_resource_create(client, &wl_compositor_interface, v, id);
    wl_resource_set_implementation(res, &compositor_implementation, data, nullptr);

    // Register client death notification (once per client connection)
    auto *cdl            = new client_destroy_listener{};
    cdl->state           = (xwm_state *)data;
    cdl->listener.notify = on_client_destroy;
    wl_client_add_destroy_listener(client, &cdl->listener);

    XWM_LOG_DEBUG << "compositor: bind version=" << v << std::endl;
}

void compositor_global_create(struct xwm_state *state)
{
    wl_list_init(&state->surfaces);
    if (const char *h = getenv("XWM_HOLD_BUFFERS")) state->hold_buffers = strcmp(h, "0") != 0;
    wl_global_create(state->display, &wl_compositor_interface, 5, state, compositor_bind);
}

void subcompositor_global_create(struct xwm_state *state)
{
    wl_global_create(state->display, &wl_subcompositor_interface, 1, state, subcompositor_bind);
}

void compositor_tick(struct xwm_state *state)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t ms = (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);

    // Content committed since the last tick counts as presented now; the
    // refresh period is only fixed at 60Hz (not while idle-throttled).
    const uint64_t seq        = ++state->frame_seq;
    const uint32_t refresh_ns = state->frame_timer_idle ? 0 : 1000000000u / 60;

    xwm_surface_data *surf;
    wl_list_for_each(surf, &state->surfaces, link)
    {
        fire_frame_callbacks(&surf->current.frame_callbacks, ms);
        presentation_present(&surf->current.presentation_feedback, ts, refresh_ns, seq);
    }
}

static constexpr int FRAME_INTERVAL_MS = 16; // ~60Hz

// While nobody watches, apps drawing for frame callbacks needn't run at
// 60Hz: they are paced at the idle interval until a viewer attaches.
static int frame_interval(struct xwm_state *state)
{
    state->frame_timer_idle =
        state->idle_frame_interval_ms > FRAME_INTERVAL_MS && !session_has_viewers(state);
    return state->frame_timer_idle ? state->idle_frame_interval_ms : FRAME_INTERVAL_MS;
}

static int on_frame_timer(void *data)
{
    auto *state = (xwm_state *)data;
    compositor_tick(state);
    wl_event_source_timer_update(state->frame_timer, frame_interval(state));
    return 0;
}

void compositor_start_frame_timer(struct xwm_state *state)
{
    if (const char *iv = getenv("XWM_IDLE_FRAME_INTERVAL_MS")) {
        char *end = nullptr;
        long  ms  = strtol(iv, &end, 10);
        if (end != iv && *end == '\0' && ms >= FRAME_INTERVAL_MS && ms <= 60000)
            state->idle_frame_interval_ms = (int)ms;
        else
            fprintf(stderr, "compositor: ignoring invalid XWM_IDLE_FRAME_INTERVAL_MS=%s\n", iv);
    }
    state->frame_timer =
        wl_event_loop_add_timer(wl_display_get_event_loop(state->display), on_frame_timer, state);
    if (state->frame_timer) wl_event_source_timer_update(state->frame_timer, frame_interval(state));
}

void compositor_viewer_attached(struct xwm_state *state)
{
    if (state->frame_timer && state->frame_timer_idle) {
        state->frame_timer_idle = false;
        wl_event_source_timer_update(state->frame_timer, 1);
    }
}

void compositor_send_enter_for_output(struct xwm_state *state, struct wl_resource *output_res)
{
    wl_client        *client = wl_resource_get_client(output_res);
    xwm_surface_data *surf;
    wl_list_for_each(surf, &state->surfaces, link)
    {
        if (surf->entered && wl_resource_get_client(surf->self) == client)
            wl_surface_send_enter(surf->self, output_res);
    }
}
