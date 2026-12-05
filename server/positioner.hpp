#pragma once
/*
 * xdg_positioner placement, as specified by xdg-shell: pure geometry with no
 * Wayland dependencies, so it can be unit tested (tests/test_positioner.cpp).
 *
 * Coordinates: the anchor rect and the result are relative to the parent
 * surface's window geometry.  The constraint area is given in the same
 * coordinate space (the caller translates the output into it).  All
 * arithmetic is done in 64 bits, so any int32 input is safe; the result is
 * clamped to the int32 range.
 */
#include <stdint.h>

struct xwm_rect32 {
    int32_t x = 0, y = 0, w = 0, h = 0;
};

// The constraint area: 64-bit so callers can offset it by sums of positions.
struct xwm_rect64 {
    int64_t x = 0, y = 0, w = 0, h = 0;
};

struct xwm_positioner {
    int32_t    width = 0, height = 0; // popup size (set_size)
    xwm_rect32 anchor_rect;
    uint32_t   anchor                = 0; // xdg_positioner.anchor
    uint32_t   gravity               = 0; // xdg_positioner.gravity
    uint32_t   constraint_adjustment = 0;
    int32_t    offset_x = 0, offset_y = 0;
};

// Final popup geometry: the unconstrained position, adjusted (per axis: flip,
// then slide, then resize, as enabled by constraint_adjustment) to fit
// `constraint`.  A flip inverts anchor, gravity and offset on that axis.  An
// empty constraint area (w or h <= 0) means no constraint.
xwm_rect32 xwm_positioner_place(const xwm_positioner &p, const xwm_rect64 &constraint);
