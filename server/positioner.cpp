#include "positioner.hpp"
#include "../xdg-shell-server.h"
#include <algorithm>

// Anchor and gravity share their encoding: NONE, TOP, BOTTOM, LEFT, RIGHT,
// TOP_LEFT, BOTTOM_LEFT, TOP_RIGHT, BOTTOM_RIGHT.
static bool has_left(uint32_t v)
{
    return v == XDG_POSITIONER_ANCHOR_LEFT || v == XDG_POSITIONER_ANCHOR_TOP_LEFT ||
           v == XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
}
static bool has_right(uint32_t v)
{
    return v == XDG_POSITIONER_ANCHOR_RIGHT || v == XDG_POSITIONER_ANCHOR_TOP_RIGHT ||
           v == XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
}
static bool has_top(uint32_t v)
{
    return v == XDG_POSITIONER_ANCHOR_TOP || v == XDG_POSITIONER_ANCHOR_TOP_LEFT ||
           v == XDG_POSITIONER_ANCHOR_TOP_RIGHT;
}
static bool has_bottom(uint32_t v)
{
    return v == XDG_POSITIONER_ANCHOR_BOTTOM || v == XDG_POSITIONER_ANCHOR_BOTTOM_LEFT ||
           v == XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
}

static uint32_t compose(bool top, bool bottom, bool left, bool right)
{
    if (top && left) return XDG_POSITIONER_ANCHOR_TOP_LEFT;
    if (top && right) return XDG_POSITIONER_ANCHOR_TOP_RIGHT;
    if (bottom && left) return XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    if (bottom && right) return XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    if (top) return XDG_POSITIONER_ANCHOR_TOP;
    if (bottom) return XDG_POSITIONER_ANCHOR_BOTTOM;
    if (left) return XDG_POSITIONER_ANCHOR_LEFT;
    if (right) return XDG_POSITIONER_ANCHOR_RIGHT;
    return XDG_POSITIONER_ANCHOR_NONE;
}
static uint32_t flip_x(uint32_t v)
{
    return compose(has_top(v), has_bottom(v), has_right(v), has_left(v));
}
static uint32_t flip_y(uint32_t v)
{
    return compose(has_bottom(v), has_top(v), has_left(v), has_right(v));
}

xwm_rect32 xwm_positioner_unconstrained(const xwm_positioner &p)
{
    const xwm_rect32 &a = p.anchor_rect;
    // Anchor point on the anchor rect's edge (centre of an edge, or the middle).
    int32_t ax = has_left(p.anchor) ? a.x : has_right(p.anchor) ? a.x + a.w : a.x + a.w / 2;
    int32_t ay = has_top(p.anchor) ? a.y : has_bottom(p.anchor) ? a.y + a.h : a.y + a.h / 2;
    ax += p.offset_x;
    ay += p.offset_y;
    // Gravity: the direction the popup extends from the anchor point.
    xwm_rect32 r;
    r.w = p.width;
    r.h = p.height;
    r.x = has_left(p.gravity) ? ax - p.width : has_right(p.gravity) ? ax : ax - p.width / 2;
    r.y = has_top(p.gravity) ? ay - p.height : has_bottom(p.gravity) ? ay : ay - p.height / 2;
    return r;
}

// How far [pos, pos+len) sticks out of [lo, hi) on each side.
static int32_t over_lo(int32_t pos, int32_t lo) { return std::max(0, lo - pos); }
static int32_t over_hi(int32_t pos, int32_t len, int32_t hi) { return std::max(0, pos + len - hi); }
static bool    fits(int32_t pos, int32_t len, int32_t lo, int32_t hi)
{
    return over_lo(pos, lo) == 0 && over_hi(pos, len, hi) == 0;
}

// One axis of the spec's unconstrain procedure.  pos/len: the popup on this
// axis; flipped_pos: its position with anchor and gravity flipped on this
// axis; [lo, hi): the constraint area.
static void unconstrain_axis(int32_t &pos, int32_t &len, int32_t flipped_pos, int32_t lo,
                             int32_t hi, bool flip, bool slide, bool resize)
{
    if (fits(pos, len, lo, hi)) return;
    // Flip: only if the flipped position isn't constrained either; otherwise
    // the position before the flip stands.
    if (flip && fits(flipped_pos, len, lo, hi)) {
        pos = flipped_pos;
        return;
    }
    // Slide: move towards the area.  Too big to fit: the leading (top/left)
    // edge is aligned with the area.
    if (slide) {
        if (over_hi(pos, len, hi) > 0) pos = hi - len;
        if (over_lo(pos, lo) > 0) pos = lo;
        if (fits(pos, len, lo, hi)) return;
    }
    // Resize: cut off whatever is still outside.
    if (resize) {
        int32_t start = std::max(pos, lo);
        int32_t end   = std::min(pos + len, hi);
        if (end > start) {
            pos = start;
            len = end - start;
        }
    }
}

xwm_rect32 xwm_positioner_place(const xwm_positioner &p, const xwm_rect32 &c)
{
    xwm_rect32 r = xwm_positioner_unconstrained(p);
    if (c.w <= 0 || c.h <= 0) return r;
    const uint32_t ca = p.constraint_adjustment;

    xwm_positioner fx = p;
    fx.anchor         = flip_x(p.anchor);
    fx.gravity        = flip_x(p.gravity);
    unconstrain_axis(r.x, r.w, xwm_positioner_unconstrained(fx).x, c.x, c.x + c.w,
                     ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X,
                     ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
                     ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X);

    xwm_positioner fy = p;
    fy.anchor         = flip_y(p.anchor);
    fy.gravity        = flip_y(p.gravity);
    unconstrain_axis(r.y, r.h, xwm_positioner_unconstrained(fy).y, c.y, c.y + c.h,
                     ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
                     ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y,
                     ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y);
    return r;
}
