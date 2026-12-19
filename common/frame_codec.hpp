#pragma once
/*
 * XWM_MSG_FRAME encoding and decoding, shared by xw-server and xw-view.
 *
 * Payload layout (see xwm_frame in wire.hpp):
 *   xwm_frame header
 *   num_rects * xwm_rect            (0 rects = the whole surface)
 *   pixel data, pixel_data_bytes long
 *
 * Pixel data is the covered pixels packed tightly (width*4 bytes per row):
 * the whole surface for a full frame, otherwise each rect's rows in order.
 * With XWM_ENC_ZLIB (or the older alias XWM_ENC_DIRTY) that byte stream is
 * zlib-deflated, with XWM_ENC_ZSTD it is one zstd frame recording its
 * content size (protocol 12), and with XWM_ENC_RAW it is sent as is.
 *
 * Protocol 27 can set XWM_FRAME_BAND on a single full-width rectangle.
 * These rectangles replace the full image in row order, starting at y=0.
 * The viewer stages them separately until the last row arrives.
 *
 * A rect update is only valid against a framebuffer of the same width,
 * height, format and buffer scale; the server sends a full frame first and
 * whenever any of those change.  buffer_scale must be 1..XWM_MAX_BUFFER_SCALE.
 */
#include "wire.hpp"
#include <stddef.h>
#include <stdint.h>
#include <vector>

// Wayland sets no upper bound on scales; this only rejects nonsense values.
static constexpr uint32_t XWM_MAX_BUFFER_SCALE = 256;

struct xwm_framebuffer {
    uint32_t             width  = 0;
    uint32_t             height = 0;
    uint32_t             format = 0;
    uint32_t             scale  = 1; // buffer scale: pixels per logical unit
    std::vector<uint8_t> pixels;     // width*height*4, tightly packed

    // The last complete image stays available for redraw during a transfer.
    xwm_frame            assembling{};
    std::vector<uint8_t> bands; // nonempty until the last row arrives
};

struct xwm_encode_options {
    bool   compress           = true;
    int    zlib_level         = 1;         // Z_BEST_SPEED
    size_t compress_max_bytes = 1u << 20;  // larger updates are sent raw
    size_t sample_bytes       = 64u << 10; // trial-compress this much first...
    double min_sample_ratio   = 1.5;       // ...and send raw if it shrinks less
    bool   zstd               = false;     // XWM_ENC_ZSTD rather than ZLIB (viewers at 12+)
    int    zstd_level         = 1;
    bool   packed             = false; // input already contains just the covered pixels
    bool   band               = false; // one full-width strip of a replacement image
};

// Copy the covered rows into a tightly packed worker buffer.
void xwm_gather_pixels(uint8_t *dst, uint32_t width, uint32_t height, const uint8_t *pixels,
                       const std::vector<xwm_rect> &rects);

// Encode a FRAME payload into out (which is cleared), leaving `prefix` zero
// bytes at the front for the caller's message header.  `pixels` is the whole
// surface, tightly packed.  Empty `rects` sends the full surface; rects must
// lie within the surface. Returns false with empty output when the worst
// case (RAW) would exceed the wire limit. With opt.packed, pixels points
// to the concatenated rectangle rows instead of a whole surface.
bool xwm_encode_frame(std::vector<uint8_t> &out, size_t prefix, uint32_t surface_id, uint32_t width,
                      uint32_t height, uint32_t format, uint32_t buffer_scale,
                      const uint8_t *pixels, const std::vector<xwm_rect> &rects,
                      const xwm_encode_options &opt);

// Apply a FRAME payload to fb.  A full frame (re)initialises fb; a rect update
// requires fb to already match the frame's size, format and buffer scale.  On success,
// a band leaves fb.bands nonempty until the full image can be presented.
// Fills *rects (if non-null) with the updated rects (empty = whole surface).
// Returns false, leaving fb unchanged, if the payload is malformed or
// doesn't apply; *error (if non-null) then says why.
bool xwm_apply_frame(xwm_framebuffer &fb, const uint8_t *payload, size_t len,
                     std::vector<xwm_rect> *rects, const char **error = nullptr);
