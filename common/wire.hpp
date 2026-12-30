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
    XWM_MSG_HELLO                = 0x01, // server→viewer: version + session name
    XWM_MSG_SURFACE_NEW          = 0x10, // server→viewer: new surface appeared
    XWM_MSG_SURFACE_DEL          = 0x11, // server→viewer: surface gone
    XWM_MSG_SURFACE_MOVE         = 0x15, // server→viewer: interactive move request
    XWM_MSG_SURFACE_RESIZE       = 0x16, // server→viewer: interactive resize request
    XWM_MSG_SURFACE_MAXIMIZE     = 0x17, // server→viewer: interactive maximize request
    XWM_MSG_SURFACE_UNMAXIMIZE   = 0x18, // server→viewer: interactive unmaximize request
    XWM_MSG_SURFACE_CONFIGURE    = 0x19, // viewer→server: local configure event
    XWM_MSG_FRAME                = 0x12, // server→viewer: frame update
    XWM_MSG_CURSOR               = 0x13, // server→viewer: cursor image + hotspot
    XWM_MSG_SURFACE_TITLE        = 0x14, // server→viewer: surface title changed
    XWM_MSG_SURFACE_APP_ID       = 0x1B, // server→viewer: surface app-id changed
    XWM_MSG_POPUP_POSITION       = 0x1C, // server→viewer: popup moved (xdg_popup.reposition)
    XWM_MSG_SURFACE_INPUT_REGION = 0x1D, // server→viewer: where a surface accepts pointer input
    XWM_MSG_POPUP_PLACE          = 0x1E, // server→viewer: place a popup with the real compositor
    XWM_MSG_POPUP_ABANDON        = 0x1F, // server→viewer: the server places this popup now
    XWM_MSG_INPUT_KEY            = 0x20, // viewer→server: key event
    XWM_MSG_INPUT_PTR            = 0x21, // viewer→server: pointer event
    XWM_MSG_ATTACH_ACK           = 0x30, // viewer→server: viewer is ready
    XWM_MSG_VIEWER_OUTPUT        = 0x31, // viewer→server: the real output its windows are on
    XWM_MSG_VIEWER_KEYMAP        = 0x32, // viewer→server: the real keyboard's keymap + repeat
    XWM_MSG_POPUP_PLACED         = 0x33, // viewer→server: where the real compositor put a popup
    XWM_MSG_POPUP_DONE           = 0x34, // viewer→server: the real compositor dismissed a popup
    XWM_MSG_RUN                  = 0x35, // viewer→server: start a program in the session
    XWM_MSG_VIEWER_FEATURES      = 0x36, // viewer→server: what its real compositor can do (v22)
    XWM_MSG_SURFACE_CLOSE        = 0x37, // viewer→server: ask an app to close a toplevel (v28)
    XWM_MSG_RUN_RESULT           = 0x1A, // server→viewer: answer to XWM_MSG_RUN
    XWM_MSG_SURFACE_RESPONSIVE   = 0x40, // server→viewer: the app (not) answering pings
    XWM_MSG_CURSOR_SHAPE         = 0x41, // server→viewer: a named cursor shape (v13)
    XWM_MSG_SURFACE_STACK        = 0x42, // server→viewer: sub-surface stacking order (v15)
    XWM_MSG_SURFACE_VIEWPORT     = 0x43, // server→viewer: show part of a frame scaled (v16)
    XWM_MSG_SURFACE_GEOMETRY     = 0x44, // server→viewer: a window's geometry (v19; popups v23)
    XWM_MSG_SURFACE_SIZE_LIMITS  = 0x45, // server→viewer: a toplevel's min/max size (v20)
    XWM_MSG_SURFACE_FULLSCREEN   = 0x46, // server→viewer: app asked for (un)fullscreen (v21)
    XWM_MSG_SURFACE_MINIMIZE     = 0x47, // server→viewer: app asked to be minimized (v21)
    XWM_MSG_SURFACE_DECORATION  = 0x48, // server→viewer: who draws a toplevel's decorations (v22)
    XWM_MSG_SURFACE_PARENT      = 0x49, // server→viewer: a toplevel's parent toplevel (v24)
    XWM_MSG_SURFACE_WINDOW_MENU = 0x4A, // server→viewer: app asked for its window menu (v24)

    // Clipboard (selection) — outgoing: app clipboard → real compositor
    XWM_MSG_SEL_OFFER = 0x50, // server→viewer: app set selection (MIME list)
    XWM_MSG_SEL_CLEAR = 0x51, // server→viewer: app cleared selection
    XWM_MSG_SEL_REQ   = 0x52, // viewer→server: request data for MIME type
    XWM_MSG_SEL_DATA  = 0x53, // server→viewer: clipboard data response

    // Clipboard — incoming: real compositor clipboard → app
    XWM_MSG_SEL_INCOMING = 0x54, // viewer→server: compositor set selection (MIME list)
    XWM_MSG_SEL_FETCH    = 0x55, // server→viewer: request data from compositor selection
    XWM_MSG_SEL_FETCHED  = 0x56, // viewer→server: compositor selection data response

    // Primary selection (v14): the same messages and payloads as SEL_*, for
    // zwp_primary_selection_v1 (middle-click paste)
    XWM_MSG_PSEL_OFFER    = 0x58, // server→viewer: app set its primary selection
    XWM_MSG_PSEL_CLEAR    = 0x59, // server→viewer: app cleared it
    XWM_MSG_PSEL_REQ      = 0x5A, // viewer→server: request its data in a MIME type
    XWM_MSG_PSEL_DATA     = 0x5B, // server→viewer: answer to PSEL_REQ
    XWM_MSG_PSEL_INCOMING = 0x5C, // viewer→server: the compositor's primary selection
    XWM_MSG_PSEL_FETCH    = 0x5D, // server→viewer: request its data
    XWM_MSG_PSEL_FETCHED  = 0x5E, // viewer→server: answer to PSEL_FETCH

    // Drag-and-drop (app → real compositor direction)
    XWM_MSG_DND_START    = 0x60, // server→viewer: app initiated drag (MIME list + actions)
    XWM_MSG_DND_CANCEL   = 0x61, // server→viewer: drag was cancelled
    XWM_MSG_DND_DATA_REQ = 0x62, // viewer→server: request DnD data for MIME type
    XWM_MSG_DND_DATA     = 0x63, // server→viewer: DnD data response
};

// Payload only: the outer xwm_msg_header is not part of payload_length.
static constexpr uint32_t XWM_MAX_VIEWER_PAYLOAD    = 64u * 1024 * 1024;
static constexpr uint32_t XWM_MAX_SURFACE_DIMENSION = 16384;
static constexpr uint64_t XWM_MAX_FRAME_PIXELS      = 64ULL * 1024 * 1024;

static constexpr bool xwm_valid_frame_size(uint32_t w, uint32_t h)
{
    return w && h && w <= XWM_MAX_SURFACE_DIMENSION && h <= XWM_MAX_SURFACE_DIMENSION &&
           (uint64_t)w * h <= XWM_MAX_FRAME_PIXELS;
}

// Encoding values in XWM_MSG_FRAME: how the pixel data is compressed.  Which
// pixels are covered is given separately by num_rects (see frame_codec.hpp).
enum xwm_encoding : uint32_t {
    XWM_ENC_RAW   = 0, // uncompressed ARGB/XRGB pixels
    XWM_ENC_ZLIB  = 1, // zlib-deflated pixels
    XWM_ENC_DIRTY = 2, // accepted as an alias of XWM_ENC_ZLIB; not sent
    XWM_ENC_ZSTD  = 3, // v12: one zstd frame (with its content size)
};

// Protocol 27: OR this flag into the encoding for a full image sent in
// consecutive, full-width rectangles. Row zero starts (or restarts) the
// image. The last row completes it. Other surfaces can be interleaved.
static constexpr uint32_t XWM_FRAME_BANDS_VERSION = 27;
static constexpr uint32_t XWM_FRAME_BAND          = 1u << 31u;

// Protocol versions.  The server's HELLO carries the newest version it
// speaks and the oldest; the viewer's ATTACH_ACK carries the newest it
// speaks.  Both then use the lower of the two newest versions, which must
// be at least either side's oldest (else the viewer gives up, or the server
// closes the connection).  Messages a side doesn't know are skipped, so a
// side only needs to check the agreed version before sending something
// newer (xwm_agree_version).  The server sends the session's state (and
// everything else but HELLO and RUN_RESULT) only after ATTACH_ACK, so it is
// always in the agreed version.
//   1: FRAME always covers the whole surface
//   2: FRAME may carry damage rects (num_rects > 0), RAW or ZLIB
//   3: FRAME carries the buffer scale; VIEWER_OUTPUT / VIEWER_KEYMAP; a
//      modifiers-only INPUT_KEY (key == XWM_KEY_MODIFIERS_ONLY) is not a key
//   4: POPUP_POSITION; popup_x/y are relative to the parent's window
//      geometry (= the origin of its cropped image), and may name a parent
//      that is itself a popup
//   5: CURSOR carries the cursor surface's buffer scale
//   6: SURFACE_INPUT_REGION
//   7: POPUP_PLACE / POPUP_PLACED / POPUP_DONE (popups placed by the
//      primary viewer's real compositor)
//   8: RUN / RUN_RESULT (the server starts a program in the session)
//   9: SURFACE_RESPONSIVE
//  10: version negotiation: HELLO.min_version, ATTACH_ACK carries the
//      viewer's version
//  11: INPUT_PTR XWM_PTR_SCROLL (a whole wl_pointer scroll frame: source,
//      value120, stop, direction)
//  12: FRAME may be XWM_ENC_ZSTD (sent instead of ZLIB to viewers at 12+)
//  13: CURSOR_SHAPE (wp_cursor_shape_v1)
//  14: PSEL_* (primary selection)
//  15: SURFACE_STACK (wl_subsurface.place_above/place_below)
//  16: SURFACE_VIEWPORT (wp_viewporter)
//  17: VIEWER_OUTPUT may carry a fractional scale (xwm_viewer_output_fractional)
//  18: SURFACE_CONFIGURE.state is a set of states (xwm_configure_state_bit);
//      before, it is a single xdg_toplevel state (0: none)
//  19: SURFACE_GEOMETRY (a toplevel's window geometry)
//  20: SURFACE_SIZE_LIMITS (a toplevel's minimum and maximum size)
//  21: SURFACE_FULLSCREEN / SURFACE_MINIMIZE (xdg_toplevel requests, passed
//      to the primary viewer's real window like SURFACE_MAXIMIZE)
//  22: VIEWER_FEATURES / SURFACE_DECORATION (xdg-decoration: server-side
//      decorations drawn by the viewer's real compositor)
//  23: SURFACE_GEOMETRY for xdg_popups too (set on real popups)
//  24: SURFACE_PARENT / SURFACE_WINDOW_MENU (xdg_toplevel.set_parent and
//      show_window_menu, passed to the real windows)
//  25: POPUP_PLACE carries xwm_popup_place_parent and may have
//      XWM_POPUP_PLACE_PARENT_CONFIGURE (set_parent_size/_configure)
//  26: SEL, PSEL and DND requests and data replies carry request IDs.
//  27: FRAME can replace a surface in consecutive full-width bands.
//  28: SURFACE_CLOSE (a viewer asks an app to close a toplevel)
static constexpr uint32_t XWM_PROTOCOL_VERSION     = 28;
static constexpr uint32_t XWM_PROTOCOL_MIN_VERSION = 10;

// The version two sides use: the lower newest version, or 0 if they share
// none.
static inline uint32_t xwm_agree_version(uint32_t our_min, uint32_t our_max, uint32_t their_min,
                                         uint32_t their_max)
{
    uint32_t v = our_max < their_max ? our_max : their_max;
    return v >= our_min && v >= their_min ? v : 0;
}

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
    uint32_t version;          // newest version the server speaks
    char     session_name[64]; // null-terminated session name
    uint32_t min_version;      // oldest version the server speaks
};

// Surface role values.  Values 0-2 are transmitted in xwm_surface_new.role.
// XWM_SURFACE_ROLE_CURSOR (3) is server-internal and never sent over the wire.
enum xwm_surface_role : uint32_t {
    XWM_SURFACE_ROLE_NONE     = 0, // unroled / treated as toplevel
    XWM_SURFACE_ROLE_TOPLEVEL = 1,
    XWM_SURFACE_ROLE_POPUP    = 2,
    XWM_SURFACE_ROLE_CURSOR   = 3, // server-internal: wl_pointer.set_cursor surface
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_NEW payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_new {
    uint32_t surface_id;
    uint32_t width;
    uint32_t height;
    uint32_t format;    // WL_SHM_FORMAT_*
    uint32_t role;      // xwm_surface_role
    uint32_t parent_id; // popup: parent surface_id (0 otherwise)
    int32_t  popup_x;   // popup: x position relative to parent
    int32_t  popup_y;   // popup: y position relative to parent
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_INPUT_REGION payload: the part of a surface that accepts
// pointer input (wl_surface.set_input_region), in logical coordinates of the
// surface's image as viewers have it (cropped to the window geometry).
// Followed by num_rects xwm_region_rect.  With XWM_INPUT_REGION_ALL the whole
// surface accepts input and num_rects is 0 (the default: a surface with no
// SURFACE_INPUT_REGION accepts input everywhere).
// ---------------------------------------------------------------------------
static constexpr uint32_t XWM_INPUT_REGION_ALL       = 1u << 0;
static constexpr uint32_t XWM_MAX_INPUT_REGION_RECTS = 256;

struct __attribute__((packed)) xwm_surface_input_region {
    uint32_t surface_id;
    uint32_t flags; // XWM_INPUT_REGION_*
    uint32_t num_rects;
};
struct __attribute__((packed)) xwm_region_rect {
    int32_t x, y, w, h;
};

// ---------------------------------------------------------------------------
// XWM_MSG_POPUP_PLACE (server→primary viewer): place popup `surface_id` on
// its parent with the real compositor, so it is constrained by the real
// output and window position.  The rules are the app's xdg_positioner, with
// the anchor rect translated into the parent's image coordinates (what the
// viewer shows; the same space the answer is in).  The viewer answers
// POPUP_PLACED with the same token, or declines (status 1) if it can't, e.g.
// the parent isn't shown as a real xdg surface.  An unanswered request falls
// back to the server's own placement after a short timeout.  Later
// geometry changes from the real compositor (reactive popups) are sent as
// POPUP_PLACED with token 0.
// ---------------------------------------------------------------------------
static constexpr uint32_t XWM_POPUP_PLACE_GRAB       = 1u << 0; // the app asked for a grab
static constexpr uint32_t XWM_POPUP_PLACE_REPOSITION = 1u << 1; // reposition an existing popup
static constexpr uint32_t XWM_POPUP_PLACE_REACTIVE   = 1u << 2; // xdg_positioner.set_reactive
// v25: xdg_positioner.set_parent_configure (the app answers its parent's
// latest configure: the viewer gives its real parent's latest serial)
static constexpr uint32_t XWM_POPUP_PLACE_PARENT_CONFIGURE = 1u << 3;

struct __attribute__((packed)) xwm_popup_place {
    uint32_t surface_id;
    uint32_t parent_id;
    uint32_t token;
    uint32_t flags; // XWM_POPUP_PLACE_*
    int32_t  width, height;
    int32_t  anchor_x, anchor_y, anchor_w, anchor_h;
    uint32_t anchor, gravity, constraint_adjustment; // xdg_positioner enums
    int32_t  offset_x, offset_y;
};

// v25: appended to POPUP_PLACE (viewers at 25+ only): the parent's future
// window geometry size the app gave (xdg_positioner.set_parent_size), 0x0
// for none.
struct __attribute__((packed)) xwm_popup_place_parent {
    int32_t parent_width, parent_height;
};

static constexpr uint32_t XWM_POPUP_PLACED_OK       = 0;
static constexpr uint32_t XWM_POPUP_PLACED_DECLINED = 1;

struct __attribute__((packed)) xwm_popup_placed {
    uint32_t surface_id;
    uint32_t token;  // from POPUP_PLACE, or 0 for an unsolicited update
    uint32_t status; // XWM_POPUP_PLACED_*
    int32_t  x, y;   // relative to the parent's image
    int32_t  width, height;
};

struct __attribute__((packed)) xwm_popup_done {
    uint32_t surface_id;
};

// XWM_MSG_POPUP_ABANDON (server→viewers): the server no longer uses a real
// compositor's placement for popup `surface_id` (its viewer didn't answer
// in time, the primary viewer changed, or its parent's image moved).  A
// viewer showing it as a real xdg_popup replaces that with a subsurface at
// the server's position, which follows as POPUP_POSITION.  Later answers or
// configures for the old placement are ignored.
struct __attribute__((packed)) xwm_popup_abandon {
    uint32_t surface_id;
};

// ---------------------------------------------------------------------------
// XWM_MSG_RUN (viewer→server): start a program as an app of the session.
// The header is followed by `argc` NUL-terminated strings (the program,
// searched in the server's PATH, then its arguments) filling the rest of
// the payload exactly.  The server runs it in its own environment (working
// directory, namespaces, environment variables) with WAYLAND_DISPLAY set to
// the session, DISPLAY and WAYLAND_SOCKET removed, toolkits asked for their
// Wayland backend, stdin from /dev/null and in a new session (setsid).  It
// always answers with XWM_MSG_RUN_RESULT carrying the same token.  (Only
// processes with the server's uid can connect at all.)  `xw-server
// --no-run` refuses every request (EPERM).
// ---------------------------------------------------------------------------
static constexpr uint32_t XWM_RUN_MAX_ARGC  = 4096;
static constexpr uint32_t XWM_RUN_MAX_BYTES = 256 * 1024; // whole payload

struct __attribute__((packed)) xwm_run {
    uint32_t token; // echoed in RUN_RESULT
    uint32_t argc;  // >= 1; argv[0] must not be empty
};

struct __attribute__((packed)) xwm_run_result {
    uint32_t token;
    int32_t  pid;   // the program's pid, or 0 on failure
    int32_t  error; // 0, or an errno value (EINVAL: malformed request)
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_RESPONSIVE (server→viewers): whether the app owning
// toplevel `surface_id` answers xdg_wm_base.ping.  Sent for each of its
// toplevels when that changes, and after SURFACE_NEW while it is not
// responding.  A toplevel is responsive until told otherwise.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_responsive {
    uint32_t surface_id;
    uint32_t responsive; // 0 or 1
};

// ---------------------------------------------------------------------------
// XWM_MSG_POPUP_POSITION payload: new position of a popup relative to its
// parent's window geometry (the parent image's origin in the viewer)
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_popup_position {
    uint32_t surface_id;
    int32_t  x;
    int32_t  y;
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_DEL payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_del {
    uint32_t surface_id;
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_MOVE payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_move {
    uint32_t surface_id;
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_RESIZE payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_resize {
    uint32_t surface_id;
    uint32_t edges;
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_MAXIMIZE payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_maximize {
    uint32_t surface_id;
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_UNMAXIMIZE payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_unmaximize {
    uint32_t surface_id;
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_FULLSCREEN payload (v21): the app asked for its window to
// be made fullscreen (1) or not (0).  The real compositor's answer comes
// back as SURFACE_CONFIGURE.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_fullscreen {
    uint32_t surface_id;
    uint32_t fullscreen;
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_MINIMIZE payload (v21)
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_minimize {
    uint32_t surface_id;
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_DECORATION payload (v22): the decoration mode the app was
// told (zxdg_toplevel_decoration_v1.configure).  Viewers ask their real
// compositor for the same mode on their window, so a window whose app draws
// no decorations (server side) gets the real compositor's.  Sent after
// SURFACE_NEW and when it changes; none while the app has no decoration
// object (the real compositor's default applies).
// ---------------------------------------------------------------------------
enum xwm_decoration_mode : uint32_t {
    XWM_DECORATION_CLIENT_SIDE = 1, // the app draws them
    XWM_DECORATION_SERVER_SIDE = 2, // the real compositor does
};
struct __attribute__((packed)) xwm_surface_decoration {
    uint32_t surface_id;
    uint32_t mode; // xwm_decoration_mode
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_PARENT payload (v24): the toplevel a toplevel's app made
// its parent (xdg_toplevel.set_parent: a dialog's main window), 0 for none.
// Viewers set the same on their real windows, so the real compositor keeps
// dialogs above their parent.  Sent after SURFACE_NEW (if not 0) and when
// it changes, also when the parent goes (its own parent takes its place).
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_parent {
    uint32_t surface_id;
    uint32_t parent_id;
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_WINDOW_MENU payload (v24): the app asked for its window
// menu (xdg_toplevel.show_window_menu, after a button or key press) at x, y
// relative to its window geometry.  Sent to the primary viewer, which asks
// its real compositor with its own latest press.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_window_menu {
    uint32_t surface_id;
    int32_t  x, y;
};

// ---------------------------------------------------------------------------
// XWM_MSG_VIEWER_FEATURES payload (v22): what the viewer's real compositor
// can do for the session's windows, sent after ATTACH_ACK and when it
// changes.  The primary viewer's decide what apps are told.
// ---------------------------------------------------------------------------
enum xwm_viewer_feature : uint32_t {
    // Server-side decorations: the real compositor offers xdg-decoration and
    // grants server_side (a refusal clears it)
    XWM_VIEWER_FEATURE_SSD = 1u << 0,
};
struct __attribute__((packed)) xwm_viewer_features {
    uint32_t flags; // xwm_viewer_feature bits
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_CONFIGURE payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_configure {
    uint32_t surface_id;
    uint32_t width;
    uint32_t height;
    // Protocol 18+: the toplevel's states, xwm_configure_state_bit(s) for
    // each xdg_toplevel state s (1..31) the real compositor sent.  Older:
    // one xdg_toplevel state, or 0 for none.
    uint32_t state;
};
static inline uint32_t xwm_configure_state_bit(uint32_t s) { return s < 32 ? 1u << s : 0; }

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_CLOSE payload (v28): the user asked to close toplevel
// `surface_id`; the server sends its app xdg_toplevel.close.  The app decides
// what to do: SURFACE_DEL follows if the window goes, nothing if it doesn't
// (it may ask about unsaved work first).  Any attached viewer may send it,
// not only the primary.  An older server skips it.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_close {
    uint32_t surface_id;
};

// ---------------------------------------------------------------------------
// Dirty rect (used inside XWM_MSG_FRAME)
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_rect {
    uint16_t x, y, w, h;
};

// ---------------------------------------------------------------------------
// XWM_MSG_FRAME fixed header (followed by num_rects * xwm_rect, then pixels).
// Pixels are tightly packed rows of the whole surface (num_rects == 0) or of
// each rect in turn; see common/frame_codec.hpp.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_frame {
    uint32_t surface_id;
    uint32_t width;
    uint32_t height;
    uint32_t format;           // WL_SHM_FORMAT_*
    uint32_t encoding;         // xwm_encoding, optionally with XWM_FRAME_BAND
    uint32_t num_rects;        // 0 = whole surface, else rects covered
    uint32_t pixel_data_bytes; // bytes of (possibly compressed) pixel data after the rects
    uint32_t buffer_scale;     // wl_surface buffer scale (>= 1): pixels per logical unit
};

// Plan for an incompressible (RAW) update, including rectangle metadata.
static constexpr bool xwm_frame_fits(size_t rects, uint64_t bytes)
{
    constexpr size_t budget = XWM_MAX_VIEWER_PAYLOAD - sizeof(xwm_frame);
    return rects <= budget / sizeof(xwm_rect) && bytes <= budget - rects * sizeof(xwm_rect);
}

// ---------------------------------------------------------------------------
// XWM_MSG_INPUT_KEY payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_input_key {
    uint32_t surface_id;
    uint32_t time_ms;
    uint32_t key;   // Linux evdev keycode
    uint32_t state; // WL_KEYBOARD_KEY_STATE_*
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
    XWM_PTR_AXIS   = 4, // button = axis, x = value (wl_fixed); one axis event
    XWM_PTR_SCROLL = 5, // v11: followed by xwm_ptr_scroll; one frame of axis events
};

struct __attribute__((packed)) xwm_input_ptr {
    uint32_t surface_id;
    uint32_t time_ms;
    uint32_t event_type; // xwm_ptr_event
    int32_t  x;          // wl_fixed (as raw int32)
    int32_t  y;
    uint32_t button;       // for BUTTON events (Linux BTN_*)
    uint32_t button_state; // WL_POINTER_BUTTON_STATE_*
};

// XWM_PTR_SCROLL: the axis events of one wl_pointer.frame, for both axes
// (index: WL_POINTER_AXIS_VERTICAL_SCROLL = 0, HORIZONTAL = 1), sent after
// xwm_input_ptr in the same INPUT_PTR message.  The server replays them to
// the app as far as its wl_pointer version allows, then sends frame.
enum xwm_scroll_flags : uint32_t {
    XWM_SCROLL_HAS_SOURCE = 1u << 0,
    XWM_SCROLL_VALUE      = 1u << 1, // << axis: value[axis] is set (axis)
    XWM_SCROLL_VALUE120   = 1u << 3, // << axis: value120[axis] is set
    XWM_SCROLL_STOP       = 1u << 5, // << axis: axis_stop
    XWM_SCROLL_DIRECTION  = 1u << 7, // << axis: direction[axis] is set
};

struct __attribute__((packed)) xwm_ptr_scroll {
    uint32_t flags;        // xwm_scroll_flags
    uint32_t source;       // WL_POINTER_AXIS_SOURCE_*
    int32_t  value[2];     // wl_fixed
    int32_t  value120[2];  // high-resolution wheel steps (120 = one click)
    uint32_t direction[2]; // WL_POINTER_AXIS_RELATIVE_DIRECTION_*
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_TITLE payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_title {
    uint32_t surface_id;
    char     title[256]; // null-terminated UTF-8
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_APP_ID payload
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_app_id {
    uint32_t surface_id;
    char     app_id[256]; // null-terminated UTF-8
};

// ---------------------------------------------------------------------------
// XWM_MSG_CURSOR payload (followed by width*height*4 bytes ARGB8888)
// width=0 / height=0 means hide cursor.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_cursor {
    int32_t  hotspot_x; // surface-local (logical) coordinates
    int32_t  hotspot_y;
    uint32_t width; // buffer pixels
    uint32_t height;
    uint32_t scale; // buffer scale: pixels per logical unit (>= 1)
};

// ---------------------------------------------------------------------------
// XWM_MSG_CURSOR_SHAPE payload (v13): the app asked for a named cursor
// (wp_cursor_shape_device_v1.set_shape) instead of an image.  It replaces
// the cursor as CURSOR does, and CURSOR replaces it.  Viewers older than 13
// get nothing (they keep the previous cursor).
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_cursor_shape {
    uint32_t shape; // wp_cursor_shape_device_v1.shape, 1 (default) to XWM_CURSOR_SHAPE_MAX
};
static constexpr uint32_t XWM_CURSOR_SHAPE_MAX = 34; // zoom_out: the last shape of version 1

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_STACK (v15): the stacking order of a surface's
// sub-surfaces, bottom to top, followed by `count` uint32 surface ids; the
// parent's own id marks where the parent is (sub-surfaces before it are
// below it).  Sent when the app restacks them (applied on the parent's
// commit), and with the parent's SURFACE_NEW once it has been restacked.
// Ids the viewer doesn't know (not yet shown) still hold their place.
// Popups (xdg_popup) aren't listed; they stay above.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_stack {
    uint32_t parent_id;
    uint32_t count;
};
static constexpr uint32_t XWM_MAX_STACK_ENTRIES = 4096;

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_VIEWPORT (v16): an app's surface with a wp_viewport.  Its
// FRAMEs then carry the app's whole buffer (buffer_scale 1), and the viewer
// shows the part src_* (in the frame's pixels, wl_fixed 24.8) scaled to
// dst_w x dst_h logical units (the real compositor's wp_viewport): that is
// the image, in which popup positions, input regions and pointer
// coordinates are logical.  src_w == 0: no viewport (frames as usual).
// Sent when it changes (before a FRAME it applies to) and after SURFACE_NEW.
// A src that doesn't fit the frame the viewer has yet is for a FRAME still
// to come.  Older viewers show the whole buffer at scale 1.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_viewport {
    uint32_t surface_id;
    int32_t  src_x, src_y, src_w, src_h; // wl_fixed, frame pixels
    int32_t  dst_w, dst_h;               // logical size
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_GEOMETRY (v19): the window geometry an app set on a
// toplevel (xdg_surface.set_window_geometry), in the coordinates of the
// image the viewer shows (its logical units, origin at the image's top-left).
// It can reach outside the image: an app drawing its title bar in a
// sub-surface above the main surface has a negative y.  The viewer sets it
// on its real window, so the real compositor sizes and configures the
// window by the app's geometry, not by everything drawn around it
// (invisible resize borders, shadows).  Sent after SURFACE_NEW and when it
// changes, before the FRAME it applies to; none while the app has set none.
// From protocol 23 also for xdg_popups: a viewer showing one as a real popup
// sets it there, so the real compositor places the popup's geometry (not the
// bounding box of everything drawn) where the positioner says.  Real popup
// positioners and answers are relative to the parent's real window
// geometry: a viewer converts them from and to image coordinates with it.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_geometry {
    uint32_t surface_id;
    int32_t  x, y, width, height;
};

// ---------------------------------------------------------------------------
// XWM_MSG_SURFACE_SIZE_LIMITS (v20): the minimum and maximum size an app set
// on a toplevel (xdg_toplevel.set_min_size/set_max_size), in the viewer's
// units for that window (as SURFACE_GEOMETRY); 0 means no limit.  The
// viewer sets them on its real window, so the real compositor doesn't
// configure it smaller (or larger) than the app can draw.  Sent after
// SURFACE_NEW and when they change, before the FRAME they apply to; none
// while the app has set none.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_surface_size_limits {
    uint32_t surface_id;
    int32_t  min_width, min_height;
    int32_t  max_width, max_height;
};

// ---------------------------------------------------------------------------
// XWM_MSG_ATTACH_ACK payload: the newest version the viewer speaks.  An
// empty ACK counts as XWM_PROTOCOL_MIN_VERSION.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_attach_ack {
    uint32_t version;
};

// ---------------------------------------------------------------------------
// XWM_MSG_VIEWER_OUTPUT payload: the real output the viewer's windows are on.
// The server presents the primary viewer's output to apps as its wl_output.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) xwm_viewer_output {
    int32_t width; // current mode, pixels
    int32_t height;
    int32_t refresh_mhz;   // current mode refresh, mHz (0 = unknown)
    int32_t scale;         // integer output scale (>= 1)
    int32_t phys_width_mm; // physical size (0 = unknown)
    int32_t phys_height_mm;
    char    make[32]; // NUL-terminated
    char    model[32];
};
// Since 17 it may be followed by the real compositor's preferred fractional
// scale for the viewer's windows (wp_fractional_scale_v1), in 120ths (180 =
// 1.5); without it the scale is `scale` * 120.  The server tells apps.
struct __attribute__((packed)) xwm_viewer_output_fractional {
    uint32_t scale120;
};

// ---------------------------------------------------------------------------
// XWM_MSG_VIEWER_KEYMAP payload: header followed by keymap_size bytes of
// XKB_V1 keymap text (NUL-terminated).  The primary viewer's keymap and repeat
// settings are what apps get, so keycodes and modifier indices forwarded in
// INPUT_KEY mean the same thing on both sides.
// ---------------------------------------------------------------------------
// format NO_KEYMAP (keymap_size 0) means the real keyboard has no keymap any
// more; the server then falls back to its built-in keymap for this viewer.
struct __attribute__((packed)) xwm_viewer_keymap {
    uint32_t format;       // WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 or _NO_KEYMAP
    int32_t  repeat_rate;  // keys per second (0 = no repeat)
    int32_t  repeat_delay; // ms
    uint32_t keymap_size;  // bytes following, including the NUL
};

// INPUT_KEY with this key carries only a modifier update.
static constexpr uint32_t XWM_KEY_MODIFIERS_ONLY = 0xFFFFFFFFu;

// ---------------------------------------------------------------------------
// Clipboard / DnD payload formats
// ---------------------------------------------------------------------------

// SEL_OFFER, SEL_INCOMING, DND_START all begin with a MIME-type list:
//   uint32_t count  — number of MIME types
//   [count null-terminated MIME strings, concatenated]
// DND_START also carries a uint32_t actions field *before* the MIME strings:
//   uint32_t num_mimes; uint32_t actions; [MIME strings...]
struct __attribute__((packed)) xwm_sel_offer_hdr {
    uint32_t num_mimes; // followed by num_mimes null-terminated strings
};

struct __attribute__((packed)) xwm_dnd_start_hdr {
    uint32_t num_mimes; // followed by num_mimes null-terminated strings
    uint32_t actions;   // WL_DATA_DEVICE_MANAGER_DND_ACTION_* bitfield
};

// SEL_REQ, SEL_FETCH, DND_DATA_REQ: which MIME type is wanted
struct __attribute__((packed)) xwm_sel_req {
    char mime[128];
};

// SEL_DATA, SEL_FETCHED, DND_DATA: the actual data bytes
// Payload = xwm_sel_data_hdr followed by nbytes of raw data.
struct __attribute__((packed)) xwm_sel_data_hdr {
    char     mime[128];
    uint32_t nbytes;
    // followed by nbytes data bytes
};

// Protocol 26 extends both headers with a nonzero request ID, unique in
// each direction on a connection. SEL, PSEL and DND replies echo it, even
// on failure (zero data bytes, giving the reader EOF). Data follows the
// entire negotiated header. Older peers exchange only the original prefix.
static constexpr uint32_t      XWM_CLIPBOARD_IDS = 26;
struct __attribute__((packed)) xwm_sel_request {
    char     mime[128];
    uint64_t request_id;
};
struct __attribute__((packed)) xwm_sel_reply {
    char     mime[128];
    uint32_t nbytes;
    uint64_t request_id;
};
static_assert(offsetof(xwm_sel_request, request_id) == sizeof(xwm_sel_req));
static_assert(offsetof(xwm_sel_reply, request_id) == sizeof(xwm_sel_data_hdr));

static constexpr uint32_t xwm_request_size(uint32_t version)
{
    return version >= XWM_CLIPBOARD_IDS ? sizeof(xwm_sel_request) : sizeof(xwm_sel_req);
}
static constexpr uint32_t xwm_reply_size(uint32_t version)
{
    return version >= XWM_CLIPBOARD_IDS ? sizeof(xwm_sel_reply) : sizeof(xwm_sel_data_hdr);
}

// Largest clipboard / DnD transfer (nbytes) either side sends; with its
// header it is the server's largest inbound message (16 MiB).  Data that
// doesn't fit isn't transferred: the reader gets an empty transfer.  Every
// SEL_REQ / PSEL_REQ / DND_DATA_REQ / SEL_FETCH / PSEL_FETCH gets exactly one
// answer.
static constexpr uint32_t XWM_MAX_SEL_DATA_BYTES =
    16 * 1024 * 1024 - (uint32_t)sizeof(xwm_sel_data_hdr);

static constexpr uint32_t xwm_sel_limit(uint32_t version)
{
    return 16 * 1024 * 1024 - xwm_reply_size(version);
}

// ---------------------------------------------------------------------------
// Helper: write an XWM message header + payload to a fd (best-effort)
// ---------------------------------------------------------------------------
#include <unistd.h>
#include <string.h>
#include <errno.h>

static inline bool write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += static_cast<size_t>(n);
        len -= static_cast<size_t>(n);
    }
    return true;
}

static inline bool xwm_send(int fd, xwm_msg_type type, const void *payload, uint32_t len)
{
    xwm_msg_header hdr{(uint32_t)type, len};
    if (!write_all(fd, &hdr, sizeof(hdr))) return false;
    if (len > 0 && !write_all(fd, payload, len)) return false;
    return true;
}
