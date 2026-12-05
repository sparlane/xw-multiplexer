/*
 * test_positioner: unit test for server/positioner.cpp (no server).
 *
 * Expected values are worked out by hand from the xdg-shell spec, not by
 * re-running the same formulas.
 */
#include "../server/positioner.hpp"
#include "../xdg-shell-server.h"
#include <stdint.h>
#include <stdio.h>

static int failures = 0;

static void expect(const char *what, xwm_rect32 got, int x, int y, int w, int h)
{
    if (got.x != x || got.y != y || got.w != w || got.h != h) {
        fprintf(stderr, "FAIL %s: got %d,%d %dx%d, want %d,%d %dx%d\n", what, got.x, got.y, got.w,
                got.h, x, y, w, h);
        failures++;
    }
}

// A 100x50 popup anchored to the rect (200,100) 40x20.
static xwm_positioner base(uint32_t anchor, uint32_t gravity)
{
    xwm_positioner p;
    p.width       = 100;
    p.height      = 50;
    p.anchor_rect = {200, 100, 40, 20};
    p.anchor      = anchor;
    p.gravity     = gravity;
    return p;
}

int main()
{
    const xwm_rect64 none{}; // no constraint

    // ---- anchor points (gravity BOTTOM_RIGHT: popup's top-left at the point)
    const uint32_t BR = XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
    expect("anchor none", xwm_positioner_place(base(XDG_POSITIONER_ANCHOR_NONE, BR), none), 220,
           110, 100, 50);
    expect("anchor top", xwm_positioner_place(base(XDG_POSITIONER_ANCHOR_TOP, BR), none), 220, 100,
           100, 50);
    expect("anchor bottom", xwm_positioner_place(base(XDG_POSITIONER_ANCHOR_BOTTOM, BR), none), 220,
           120, 100, 50);
    expect("anchor left", xwm_positioner_place(base(XDG_POSITIONER_ANCHOR_LEFT, BR), none), 200,
           110, 100, 50);
    expect("anchor right", xwm_positioner_place(base(XDG_POSITIONER_ANCHOR_RIGHT, BR), none), 240,
           110, 100, 50);
    expect("anchor top_left", xwm_positioner_place(base(XDG_POSITIONER_ANCHOR_TOP_LEFT, BR), none),
           200, 100, 100, 50);
    expect("anchor bottom_right",
           xwm_positioner_place(base(XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT, BR), none), 240, 120, 100,
           50);

    // ---- gravity (anchor BOTTOM_LEFT: point 200,120)
    const uint32_t BL = XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    expect("gravity none", xwm_positioner_place(base(BL, XDG_POSITIONER_GRAVITY_NONE), none), 150,
           95, 100, 50);
    expect("gravity top", xwm_positioner_place(base(BL, XDG_POSITIONER_GRAVITY_TOP), none), 150, 70,
           100, 50);
    expect("gravity bottom", xwm_positioner_place(base(BL, XDG_POSITIONER_GRAVITY_BOTTOM), none),
           150, 120, 100, 50);
    expect("gravity left", xwm_positioner_place(base(BL, XDG_POSITIONER_GRAVITY_LEFT), none), 100,
           95, 100, 50);
    expect("gravity right", xwm_positioner_place(base(BL, XDG_POSITIONER_GRAVITY_RIGHT), none), 200,
           95, 100, 50);
    expect("gravity top_left",
           xwm_positioner_place(base(BL, XDG_POSITIONER_GRAVITY_TOP_LEFT), none), 100, 70, 100, 50);
    expect("gravity top_right",
           xwm_positioner_place(base(BL, XDG_POSITIONER_GRAVITY_TOP_RIGHT), none), 200, 70, 100,
           50);

    // ---- offset
    {
        auto p     = base(BL, BR);
        p.offset_x = 5;
        p.offset_y = -3;
        expect("offset", xwm_positioner_place(p, none), 205, 117, 100, 50);
    }

    // A typical dropdown: below the anchor, extending right.
    auto menu = [](int32_t ax, int32_t ay) {
        xwm_positioner p;
        p.width       = 100;
        p.height      = 80;
        p.anchor_rect = {ax, ay, 30, 20};
        p.anchor      = XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
        p.gravity     = XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
        return p;
    };
    const xwm_rect64 area{0, 0, 400, 300};

    // ---- already fits: no adjustment even with every adjustment enabled
    {
        auto p                  = menu(50, 50);
        p.constraint_adjustment = 0x3f;
        expect("fits", xwm_positioner_place(p, area), 50, 70, 100, 80);
    }

    // ---- flip_x: 360..460 is off the right edge; flipped (extending left from
    // the anchor's right edge, x = 360 + 30 - 100 = 290, so 290..390) fits.
    {
        auto p                  = menu(360, 50);
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X;
        expect("flip_x", xwm_positioner_place(p, area), 290, 70, 100, 80);
    }
    // ---- flip_x where the flipped position doesn't fit either: 380..480 off
    // the right; flipped 310..410 still off it, so the spec keeps 380.
    {
        auto p                  = menu(380, 50);
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X;
        expect("flip_x not fitting", xwm_positioner_place(p, area), 380, 70, 100, 80);
    }
    // ---- flip_y: off the bottom, flipped (above the anchor) fits: y = 250 - 80.
    {
        auto p                  = menu(50, 250);
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y;
        expect("flip_y", xwm_positioner_place(p, area), 50, 170, 100, 80);
    }
    // ---- flip that doesn't help: a 380-wide popup in a 400-wide area anchored
    // at x=200 overflows both ways; the spec keeps the unflipped position.
    {
        auto p                  = menu(200, 50);
        p.width                 = 380;
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X;
        expect("flip_x not helping", xwm_positioner_place(p, area), 200, 70, 380, 80);
    }
    // ---- slide_x: off the right edge, slid back in: x = 400 - 100.
    {
        auto p                  = menu(360, 50);
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X;
        expect("slide_x", xwm_positioner_place(p, area), 300, 70, 100, 80);
    }
    // ---- flip preferred over slide when the flip fits
    {
        auto p                  = menu(360, 50);
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
                                  XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X;
        expect("flip before slide", xwm_positioner_place(p, area), 290, 70, 100, 80);
    }
    // ---- slide when the flip doesn't fit
    {
        auto p                  = menu(200, 50);
        p.width                 = 380;
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
                                  XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X;
        expect("slide after failed flip", xwm_positioner_place(p, area), 20, 70, 380, 80);
    }
    // ---- slide when wider than the area: the left edge wins.
    {
        auto p                  = menu(200, 50);
        p.width                 = 500;
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X;
        expect("slide too wide", xwm_positioner_place(p, area), 0, 70, 500, 80);
    }
    // ---- resize_x: 360..460 cut to 360..400
    {
        auto p                  = menu(360, 50);
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X;
        expect("resize_x", xwm_positioner_place(p, area), 360, 70, 40, 80);
    }
    // ---- resize_y after slide_y can't fit a too-tall popup
    {
        auto p                  = menu(50, 50);
        p.height                = 400;
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y |
                                  XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y;
        expect("slide then resize_y", xwm_positioner_place(p, area), 50, 0, 100, 300);
    }
    // ---- axes are independent: off the bottom-right; flip x (to 290), slide y
    // (270..350 past 300, so 220)
    {
        auto p                  = menu(360, 250);
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
                                  XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y;
        expect("flip x + slide y", xwm_positioner_place(p, area), 290, 220, 100, 80);
    }
    // ---- no adjustment allowed: constrained but unchanged
    {
        auto p = menu(380, 250);
        expect("no adjustment", xwm_positioner_place(p, area), 380, 270, 100, 80);
    }
    // ---- constraint area not at the origin (a nested popup's parent offset)
    {
        auto       p = menu(160, 10);
        xwm_rect64 shifted{-200, -50, 400, 300}; // parent at 200,50 in the area
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X;
        // unconstrained 160..260 is past 200 (the area's right edge here);
        // flipped 90..190 fits
        expect("shifted area", xwm_positioner_place(p, shifted), 90, 30, 100, 80);
    }

    // ---- a flip inverts the offset too: 365..465 is off the right edge;
    // flipped, the anchor point is 390 - 5 and the popup extends left: 285.
    {
        auto p                  = menu(360, 50);
        p.offset_x              = 5;
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X;
        expect("flip_x with offset", xwm_positioner_place(p, area), 285, 70, 100, 80);
    }
    // ---- extreme inputs: no overflow (this test is built with UBSan), the
    // result is clamped to int32 / brought into the area.
    {
        xwm_positioner p;
        p.width       = INT32_MAX;
        p.height      = INT32_MAX;
        p.anchor_rect = {INT32_MAX, INT32_MAX, INT32_MAX, INT32_MAX};
        p.anchor      = XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
        p.gravity     = XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
        p.offset_x    = INT32_MAX;
        p.offset_y    = INT32_MAX;
        expect("extreme, unconstrained", xwm_positioner_place(p, none), INT32_MAX, INT32_MAX,
               INT32_MAX, INT32_MAX);
        p.constraint_adjustment = 0x3f; // everything
        expect("extreme, constrained", xwm_positioner_place(p, area), 0, 0, 400, 300);
        p.anchor_rect           = {INT32_MIN, INT32_MIN, 0, 0};
        p.offset_x              = INT32_MIN;
        p.offset_y              = INT32_MIN;
        p.gravity               = XDG_POSITIONER_GRAVITY_TOP_LEFT;
        p.constraint_adjustment = 0;
        expect("extreme negative", xwm_positioner_place(p, none), INT32_MIN, INT32_MIN, INT32_MAX,
               INT32_MAX);
        const xwm_rect64 far{-(int64_t)INT32_MAX * 64, 0, 400, 300}; // deep nesting offset
        p.constraint_adjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X;
        expect("area beyond int32", xwm_positioner_place(p, far), INT32_MIN, INT32_MIN, INT32_MAX,
               INT32_MAX);
    }

    if (failures) {
        fprintf(stderr, "test_positioner: FAIL (%d)\n", failures);
        return 1;
    }
    printf("test_positioner: OK\n");
    return 0;
}
