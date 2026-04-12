#pragma once
/*
 * XWM inter-process wire protocol.
 *
 * All fields are little-endian.
 *
 * Every message starts with an 8-byte header:
 *   uint32_t msg_type
 *   uint32_t payload_length   (bytes following the header)
 *
 * The server listens on $XDG_RUNTIME_DIR/xwm-<name>.viewer.sock
 * (separate from the Wayland socket used by apps).
 */
#include <stdint.h>
#include <stddef.h>

// ---------------------------------------------------------------------------
// Message type constants
// ---------------------------------------------------------------------------
enum xwm_msg_type : uint32_t {
    XWM_MSG_HELLO       = 0x01,  // server→viewer: version + session name
    XWM_MSG_SURFACE_NEW = 0x10,  // server→viewer: new surface appeared
    XWM_MSG_SURFACE_DEL = 0x11,  // server→viewer: surface gone
    XWM_MSG_FRAME       = 0x12,  // server→viewer: frame update
    XWM_MSG_INPUT_KEY   = 0x20,  // viewer→server: key event
    XWM_MSG_INPUT_PTR   = 0x21,  // viewer→server: pointer event
    XWM_MSG_ATTACH_ACK  = 0x30,  // viewer→server: viewer is ready
};

// Encoding values in XWM_MSG_FRAME
enum xwm_encoding : uint32_t {
    XWM_ENC_RAW    = 0,   // uncompressed ARGB/XRGB pixels
    XWM_ENC_ZLIB   = 1,   // zlib-deflate full frame
    XWM_ENC_DIRTY  = 2,   // zlib-deflate dirty rects only
};

// ---------------------------------------------------------------------------
// Message header (8 bytes)
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_msg_header {
    uint32_t msg_type;
    uint32_t payload_length;
};

// ---------------------------------------------------------------------------
// XWM_MSG_HELLO payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_hello {
    uint32_t version;           // protocol version (currently 1)
    char     session_name[64];  // null-terminated session name
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_NEW payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_new {
    uint32_t surface_id;
    uint32_t width;
    uint32_t height;
    uint32_t format;            // WL_SHM_FORMAT_*
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_DEL payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_del {
    uint32_t surface_id;
};

// ---------------------------------------------------------------------------
// Dirty rect (used inside XWM_MSG_FRAME)
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_rect {
    uint16_t x, y, w, h;
};

// ---------------------------------------------------------------------------
// XWM_MSG_FRAME fixed header (followed by num_rects * xwm_rect, then pixels)
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_frame {
    uint32_t surface_id;
    uint32_t width;
    uint32_t height;
    uint32_t format;            // WL_SHM_FORMAT_*
    uint32_t encoding;          // xwm_encoding
    uint32_t num_rects;         // 0 = full frame
    uint32_t pixel_data_bytes;  // bytes of pixel data following the rects
};

// ---------------------------------------------------------------------------
// XWM_MSG_INPUT_KEY payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_input_key {
    uint32_t surface_id;
    uint32_t time_ms;
    uint32_t key;               // Linux evdev keycode
    uint32_t state;             // WL_KEYBOARD_KEY_STATE_*
    uint32_t mods_depressed;
    uint32_t mods_latched;
    uint32_t mods_locked;
    uint32_t group;
};

// ---------------------------------------------------------------------------
// XWM_MSG_INPUT_PTR payload
// ---------------------------------------------------------------------------
enum xwm_ptr_event : uint32_t {
    XWM_PTR_ENTER  = 0,
    XWM_PTR_LEAVE  = 1,
    XWM_PTR_MOTION = 2,
    XWM_PTR_BUTTON = 3,
    XWM_PTR_AXIS   = 4,
};

struct __attribute__((packed)) xwm_input_ptr {
    uint32_t surface_id;
    uint32_t time_ms;
    uint32_t event_type;        // xwm_ptr_event
    int32_t  x;                 // wl_fixed (as raw int32)
    int32_t  y;
    uint32_t button;            // for BUTTON events (Linux BTN_*)
    uint32_t button_state;      // WL_POINTER_BUTTON_STATE_*
};

// ---------------------------------------------------------------------------
// XWM_MSG_ATTACH_ACK payload (empty — just the header)
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Helper: write an XWM message header + payload to a fd (best-effort)
// ---------------------------------------------------------------------------
#include <unistd.h>
#include <string.h>

static inline bool xwm_send(int fd, xwm_msg_type type,
                             const void *payload, uint32_t len)
{
    xwm_msg_header hdr{ (uint32_t)type, len };
    if (write(fd, &hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr))
        return false;
    if (len > 0 && write(fd, payload, len) != (ssize_t)len)
        return false;
    return true;
}

static inline bool xwm_recv_header(int fd, xwm_msg_header *hdr)
{
    ssize_t n = read(fd, hdr, sizeof(*hdr));
    return n == (ssize_t)sizeof(*hdr);
}
