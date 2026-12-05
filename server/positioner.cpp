#include "positioner.hpp"
#include "../xdg-shell-server.h"
#include <stdint.h>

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

// Position of the popup before any constraint adjustment, optionally with
// anchor, gravity and offset inverted on an axis (the flipped candidate).
struct box64 {
    int64_t x, y, w, h;
};
static box64 unconstrained(const xwm_positioner &p, bool inv_x, bool inv_y)
{
    const uint32_t anchor =
        inv_y ? flip_y(inv_x ? flip_x(p.anchor) : p.anchor) : (inv_x ? flip_x(p.anchor) : p.anchor);
    const uint32_t gravity = inv_y ? flip_y(inv_x ? flip_x(p.gravity) : p.gravity)
                                   : (inv_x ? flip_x(p.gravity) : p.gravity);
    const int64_t  rx = p.anchor_rect.x, ry = p.anchor_rect.y;
    const int64_t  rw = p.anchor_rect.w, rh = p.anchor_rect.h;
    // Anchor point on the anchor rect's edge (centre of an edge, or the middle).
    int64_t ax = has_left(anchor) ? rx : has_right(anchor) ? rx + rw : rx + rw / 2;
    int64_t ay = has_top(anchor) ? ry : has_bottom(anchor) ? ry + rh : ry + rh / 2;
    ax += inv_x ? -(int64_t)p.offset_x : (int64_t)p.offset_x;
    ay += inv_y ? -(int64_t)p.offset_y : (int64_t)p.offset_y;
    // Gravity: the direction the popup extends from the anchor point.
    const int64_t w = p.width, h = p.height;
    box64         r{0, 0, w, h};
    r.x = has_left(gravity) ? ax - w : has_right(gravity) ? ax : ax - w / 2;
    r.y = has_top(gravity) ? ay - h : has_bottom(gravity) ? ay : ay - h / 2;
    return r;
}

// How far [pos, pos+len) sticks out of [lo, hi) on each side.
static int64_t over_lo(int64_t pos, int64_t lo) { return lo > pos ? lo - pos : 0; }
static int64_t over_hi(int64_t pos, int64_t len, int64_t hi)
{
    return pos + len > hi ? pos + len - hi : 0;
}
static bool fits(int64_t pos, int64_t len, int64_t lo, int64_t hi)
{
    return over_lo(pos, lo) == 0 && over_hi(pos, len, hi) == 0;
}

// One axis of the spec's unconstrain procedure.  pos/len: the popup on this
// axis; flipped_pos: its position with anchor, gravity and offset inverted
// on this axis; [lo, hi): the constraint area.
static void unconstrain_axis(int64_t &pos, int64_t &len, int64_t flipped_pos, int64_t lo,
                             int64_t hi, bool flip, bool slide, bool resize)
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
    // Resize: cut off whatever is still outside.  A popup with no part
    // inside the area has nothing to keep and is left as it is.
    if (resize) {
        int64_t start = pos > lo ? pos : lo;
        int64_t end   = pos + len < hi ? pos + len : hi;
        if (end > start) {
            pos = start;
            len = end - start;
        }
    }
}

static int32_t clamp32(int64_t v)
{
    return v < INT32_MIN ? INT32_MIN : v > INT32_MAX ? INT32_MAX : (int32_t)v;
}

xwm_rect32 xwm_positioner_place(const xwm_positioner &p, const xwm_rect64 &c)
{
    box64 r = unconstrained(p, false, false);
    if (c.w > 0 && c.h > 0) {
        const uint32_t ca = p.constraint_adjustment;
        unconstrain_axis(r.x, r.w, unconstrained(p, true, false).x, c.x, c.x + c.w,
                         ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X,
                         ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
                         ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X);
        unconstrain_axis(r.y, r.h, unconstrained(p, false, true).y, c.y, c.y + c.h,
                         ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
                         ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y,
                         ca & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y);
    }
    // Sizes only shrink (from positive int32s); positions may need clamping.
    return {clamp32(r.x), clamp32(r.y), clamp32(r.w), clamp32(r.h)};
}
