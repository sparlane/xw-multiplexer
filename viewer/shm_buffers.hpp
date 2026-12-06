#pragma once
// SHM buffers for one viewer surface (a window or a popup).
//
// The compositor reads a wl_buffer until it sends wl_buffer.release, so a
// buffer still attached must not be written.  Each surface has up to
// SHM_MAX_BUFFERS buffers; a frame is drawn into one the compositor has
// released, and when none is free the frame waits (want_redraw) and is drawn
// from the framebuffer when one comes back.  Each buffer remembers which
// parts of the framebuffer changed since it was last drawn, so drawing into
// it copies only those (plus the frame's own damage).
#include "../common/wire.hpp"
#include <wayland-client.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

struct ViewerDisplayImpl;

static constexpr size_t SHM_MAX_BUFFERS = 3;
// More stale rects than this and a buffer is redrawn whole.
static constexpr size_t SHM_MAX_STALE_RECTS = 32;

struct ShmBufferSet;

struct ShmBuffer {
    ShmBufferSet         *owner  = nullptr;
    struct wl_buffer     *buffer = nullptr;
    void                 *data   = nullptr;
    size_t                size   = 0;
    bool                  busy   = false; // attached; not released yet
    bool                  stale  = true;  // must be redrawn whole
    std::vector<xwm_rect> stale_rects;    // else: these parts are out of date
};

struct ShmBufferSet {
    ViewerDisplayImpl                      *impl  = nullptr;
    uint32_t                                id    = 0; // XWM surface id, to redraw it on release
    uint32_t                                width = 0, height = 0;
    std::vector<std::unique_ptr<ShmBuffer>> bufs;
    // A frame is waiting for a released buffer, and the damage to send with
    // it (everything since the last commit).
    bool                  want_redraw = false;
    bool                  damage_all  = true;
    std::vector<xwm_rect> damage;
};

// The framebuffer changed: `rects` (empty = everything) are out of date in
// every buffer and are damage for the next commit.  A size change drops the
// buffers (they are reallocated at the new size).
void shm_note_damage(ShmBufferSet &set, uint32_t width, uint32_t height,
                     const std::vector<xwm_rect> &rects);

// Draw the framebuffer (`pixels`, width x height ARGB8888, tightly packed)
// into a free buffer, attach it with the pending damage, and return true;
// the caller commits.  Returns false (and sets want_redraw) when every
// buffer is busy, or if a buffer can't be allocated.
bool shm_draw(ShmBufferSet &set, struct wl_surface *surf, const uint8_t *pixels);

// Destroy every buffer (the surface is going away or being replaced).
void shm_clear(ShmBufferSet &set);

// Called when a buffer of a surface with want_redraw is released: redraws
// it from its framebuffer (display.cpp).
void display_redraw_surface(ViewerDisplayImpl *impl, uint32_t id);
