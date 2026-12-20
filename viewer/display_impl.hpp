#pragma once
// Internal header shared by the viewer display, dispatch, input and picker modules.
// Not part of the public API — include only from viewer/ translation units.
#include <wayland-client.h>
#include "../xdg-shell-client.h"
#include "../common/wire.hpp"
#include "../common/frame_codec.hpp"
#include "shm_buffers.hpp"
#include "clipboard_sends.hpp"
#include <glib.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <vector>
#include <utility> // std::pair

// Maximum allowed surface dimension per axis; guards against integer overflow
// in width*height*4 and OOM from malformed/malicious XWM messages.
static constexpr uint32_t MAX_SURFACE_DIMENSION = XWM_MAX_SURFACE_DIMENSION;

class ViewerConnection;
struct ViewerDisplayImpl;
struct Picker;

// ---------------------------------------------------------------------------
// A real-compositor output, as advertised by wl_output
// ---------------------------------------------------------------------------
struct ViewerOutput {
    struct wl_output  *output = nullptr;
    uint32_t           name   = 0; // registry name
    int32_t            width = 0, height = 0, refresh_mhz = 0;
    int32_t            scale         = 1;
    int32_t            phys_width_mm = 0, phys_height_mm = 0;
    std::string        make, model;
    bool               done = false; // a complete set of properties has arrived
    ViewerDisplayImpl *impl = nullptr;
};

// ---------------------------------------------------------------------------
// Per-surface state in the viewer
// ---------------------------------------------------------------------------
struct ViewerSurface {
    uint32_t           id;
    uint32_t           width;
    uint32_t           height;
    uint32_t           format;
    ViewerDisplayImpl *impl;

    // Metadata kept for the picker and for show-after-hide restore
    std::string title;
    std::string app_id;

    // Wayland client objects — null when surface is hidden
    struct wl_surface   *wl_surf  = nullptr;
    struct xdg_surface  *xdg_surf = nullptr;
    struct xdg_toplevel *toplevel = nullptr;
    ShmBufferSet         bufs;

    uint32_t            buffer_scale = 1;       // wl_surface buffer scale last set
    struct wp_viewport *viewport     = nullptr; // for a SURFACE_VIEWPORT
    // The real compositor's preferred fractional scale for this window
    struct wp_fractional_scale_v1 *fractional_scale = nullptr;
    // SURFACE_PARENT: its parent toplevel (0: none), set on the real window
    uint32_t parent_id = 0;
    // SURFACE_DECORATION: the mode the app was told (0: none), asked of the
    // real compositor with this window's decoration object
    uint32_t                            decoration_mode = 0;
    struct zxdg_toplevel_decoration_v1 *decoration      = nullptr;

    // Real outputs this window is on (wl_surface.enter/leave)
    std::vector<ViewerOutput *> on_outputs;

    bool     configured         = false;
    uint32_t configure_serial   = 0; // the latest xdg_surface.configure (set_parent_configure)
    bool     needs_resize       = false;
    bool     has_pending_config = false;
    bool     hidden             = true; // no xdg role until vs_show

    uint32_t pending_config_width  = 0;
    uint32_t pending_config_height = 0;
    uint32_t pending_config_state  = 0; // xwm_configure_state_bit()s
};

// ---------------------------------------------------------------------------
// Popup subsurface state
// ---------------------------------------------------------------------------
struct ViewerPopup {
    uint32_t            buffer_scale = 1;       // wl_surface buffer scale last set
    struct wp_viewport *viewport     = nullptr; // for a SURFACE_VIEWPORT
    uint32_t            id;
    uint32_t            parent_id;
    int32_t             x, y;
    uint32_t            width, height;

    struct wl_surface    *wl_surf    = nullptr;
    struct wl_subsurface *subsurface = nullptr; // shown as a subsurface of its parent, or...

    // ... as a real xdg_popup, placed by the real compositor (--real-popups;
    // the server asked with POPUP_PLACE).
    bool                real        = false;
    struct xdg_surface *xdg_surf    = nullptr;
    struct xdg_popup   *xdg_pop     = nullptr;
    bool                configured  = false; // first xdg_surface.configure acked
    uint32_t            place_token = 0;     // POPUP_PLACE awaiting its answer
    int32_t             cfg_x = 0, cfg_y = 0, cfg_w = 0, cfg_h = 0; // last xdg_popup.configure
    uint32_t            configure_serial = 0; // latest xdg_surface.configure (real popups)
    ShmBufferSet        bufs;
};

// ---------------------------------------------------------------------------
// Surface deferred by filter — waiting for title/app-id match
// ---------------------------------------------------------------------------
struct PendingSurface {
    xwm_surface_new info;
    std::string     title;
    std::string     app_id;
    // Last frame received while pending (stored decompressed / RAW for replay)
};

// ---------------------------------------------------------------------------
// Top-level display state
// ---------------------------------------------------------------------------
struct ViewerDisplayImpl {
    struct wl_display       *display       = nullptr;
    struct wl_registry      *registry      = nullptr;
    struct wl_compositor    *compositor    = nullptr;
    struct wl_subcompositor *subcompositor = nullptr;
    struct wl_shm           *shm           = nullptr;
    struct xdg_wm_base      *wm_base       = nullptr;

    // Pointer / cursor state
    struct wl_pointer *pointer        = nullptr;
    struct wl_seat    *seat           = nullptr;
    struct wl_surface *cursor_surf    = nullptr;
    uint32_t           cursor_scale   = 1; // buffer scale set on cursor_surf
    struct wl_buffer  *cursor_buf     = nullptr;
    void              *cursor_shm     = nullptr;
    size_t             cursor_size    = 0;
    int                cursor_fd      = -1;
    uint32_t           cursor_width   = 0;
    uint32_t           cursor_height  = 0;
    uint32_t           pointer_serial = 0;
    // CURSOR_SHAPE: the real compositor's wp_cursor_shape_v1 if it has one
    // (the device is made for `pointer` when first needed), else a cursor
    // from the theme (XCURSOR_THEME / XCURSOR_SIZE) at the output scale
    struct wp_cursor_shape_manager_v1     *cursor_shape_mgr = nullptr;
    struct wp_viewporter                  *viewporter       = nullptr;
    struct wp_fractional_scale_manager_v1 *fractional_mgr   = nullptr;
    // xdg-decoration: server-side decorations, reported with VIEWER_FEATURES
    // (unless the real compositor refused them: ssd_refused)
    struct zxdg_decoration_manager_v1 *decoration_mgr = nullptr;
    bool                               ssd_refused    = false;
    uint32_t                           features_sent  = UINT32_MAX; // none yet
    // The latest preferred fractional scale of any window (120ths; 0: none
    // yet), reported with VIEWER_OUTPUT
    uint32_t                          fractional_scale120 = 0;
    struct wp_cursor_shape_device_v1 *cursor_shape_dev    = nullptr;
    struct wl_cursor_theme           *cursor_theme        = nullptr;
    int                               cursor_theme_scale  = 0;
    uint32_t                          last_button_serial  = 0;
    uint32_t          last_input_serial = 0; // latest button or key press (popup grabs)
    uint32_t          keyboard_serial   = 0; // latest wl_keyboard.enter
    ViewerConnection *conn              = nullptr;

    std::unordered_map<uint32_t, ViewerSurface *> surfaces;
    // reverse map: real-compositor wl_surface* → XWM surface_id
    std::unordered_map<struct wl_surface *, uint32_t> wl_to_xwm_id;
    // Popup overlays keyed by server surface_id
    std::unordered_map<uint32_t, ViewerPopup> popups;

    // Input regions from SURFACE_INPUT_REGION, by surface id (absent: the
    // whole surface accepts input).  Applied to the surface's wl_surface
    // when it exists, and when it is created.
    struct InputRegion {
        bool                         all = true;
        std::vector<xwm_region_rect> rects;
    };
    std::unordered_map<uint32_t, InputRegion> input_regions;
    // Sub-surface stacking from SURFACE_STACK, by parent id: surface ids
    // bottom to top, the parent's own id where it is.  Applied when it
    // arrives and whenever one of them gets its subsurface.
    std::unordered_map<uint32_t, std::vector<uint32_t>> stack_orders;
    // SURFACE_VIEWPORTs by surface id (shown with the real wp_viewporter)
    std::unordered_map<uint32_t, xwm_surface_viewport> viewports;
    // SURFACE_GEOMETRYs by surface id: set on the toplevel's real
    // xdg_surface when it exists, and whenever its role is (re)created
    std::unordered_map<uint32_t, xwm_surface_geometry> window_geometries;
    // SURFACE_SIZE_LIMITS by surface id, set on the real xdg_toplevel likewise
    std::unordered_map<uint32_t, xwm_surface_size_limits> size_limits;

    // Window filtering
    std::unordered_set<uint32_t> filter_ids;
    std::string                  filter_pattern;
    bool                         real_popups = false; // --real-popups

    // Listener data for real xdg_popups (popups map entries move on rehash)
    struct RealPopupRef {
        ViewerDisplayImpl *impl;
        uint32_t           id;
    };
    std::unordered_map<uint32_t, std::unique_ptr<RealPopupRef>> real_popup_refs;
    // Surfaces awaiting a matching title/app-id (only used with filter_pattern)
    std::unordered_map<uint32_t, PendingSurface> pending_surfaces;

    // Current pixels of every surface, by id: the only copy outside the SHM
    // buffers.  FRAMEs (full or damage rects) are applied here first; the
    // render paths, pending-surface promotion and show-after-hide read it.
    std::unordered_map<uint32_t, xwm_framebuffer> framebuffers;

    // Real outputs, and the one the session follows: the output a viewer
    // window most recently entered (or the first one, before any window).
    std::vector<ViewerOutput *>  outputs;
    ViewerOutput                *current_output = nullptr;
    bool                         output_sent    = false;
    xwm_viewer_output            last_output_sent{};
    xwm_viewer_output_fractional last_fractional_sent{};

    // Surfaces excluded by --surface: their FRAMEs are dropped unseen.
    std::unordered_set<uint32_t> ignored_surfaces;

    // Picker window
    Picker    *picker    = nullptr;
    GMainLoop *main_loop = nullptr;

    bool running = false;

    // Protocol version agreed with the server (from its HELLO)
    uint32_t protocol_version = XWM_PROTOCOL_MIN_VERSION;

    // Owned input capture state — freed by input_cleanup()
    struct InputState *input_state = nullptr;

    // --- Clipboard (selection) ---

    // Data device manager bound from the real compositor (used by input.cpp)
    struct wl_data_device_manager *data_device_manager = nullptr;
    // Our data device on the real compositor (bound in input_init)
    struct wl_data_device *data_device = nullptr;
    // Our outgoing data source (for when the app sets the clipboard)
    struct wl_data_source *sel_source = nullptr;
    // The real compositor's current selection offer (for incoming clipboard)
    struct wl_data_offer *incoming_offer = nullptr;
    // MIME types from the real compositor's current selection
    std::vector<std::string>           incoming_offer_mimes;
    ClipboardSends                     sends;
    std::vector<struct PendingFetch *> fetches;
    // Primary selection (display_primary.cpp): the same, with PSEL_*
    struct zwp_primary_selection_device_manager_v1 *psel_manager = nullptr;
    struct zwp_primary_selection_device_v1         *psel_device  = nullptr;
    struct zwp_primary_selection_source_v1         *psel_source  = nullptr; // the app's
    struct zwp_primary_selection_offer_v1          *psel_offer   = nullptr; // the compositor's
    // Toplevels whose app isn't answering pings (SURFACE_RESPONSIVE)
    std::unordered_set<uint32_t> unresponsive;

    // --- Drag-and-drop ---

    // Our DnD data source on the real compositor (set when DND_START arrives)
    struct wl_data_source *dnd_source = nullptr;
};

// ---------------------------------------------------------------------------
// Surface and cursor operations — display.cpp
// ---------------------------------------------------------------------------
ViewerSurface *vs_create(ViewerDisplayImpl *impl, const xwm_surface_new &sn);
void           vs_destroy(ViewerSurface *vs);
void           vs_apply_geometry(ViewerDisplayImpl *impl, ViewerSurface *vs);
void           vs_apply_decoration(ViewerDisplayImpl *impl, ViewerSurface *vs);
void           vs_apply_parents(ViewerDisplayImpl *impl, ViewerSurface *vs);
void vs_render_frame(ViewerDisplayImpl *impl, ViewerSurface *vs, const xwm_framebuffer &fb,
                     const std::vector<xwm_rect> &rects);
void vs_update_cursor(ViewerDisplayImpl *impl, const xwm_cursor &hdr, const uint8_t *pixels);
void vs_set_cursor_shape(ViewerDisplayImpl *impl, uint32_t shape);
void vs_hide(ViewerDisplayImpl *impl, ViewerSurface *vs);
void vs_show(ViewerDisplayImpl *impl, ViewerSurface *vs);
void vs_promote_pending(ViewerDisplayImpl *impl, PendingSurface &ps);
// Set the window title: the app's, marked while it isn't responding.
void vs_apply_title(ViewerDisplayImpl *impl, ViewerSurface *vs);

// Send XWM_MSG_VIEWER_OUTPUT for the output our windows are on, if it changed.
void display_report_output(ViewerDisplayImpl *impl);

void display_report_features(ViewerDisplayImpl *impl);

// dispatch.cpp borrows the connection and display for each callback.
// The picker removes the socket watch before either object is destroyed.
gboolean on_server_fd(gint fd, GIOCondition condition, gpointer data);
void     display_apply_message(ViewerDisplayImpl *impl, const xwm_msg_header &hdr,
                               std::vector<uint8_t> &payload);

// ---------------------------------------------------------------------------
// Popups — display_popup.cpp
// ---------------------------------------------------------------------------
// Set the input region recorded for surface `id` on `surf` (commit if asked).
void apply_input_region(ViewerDisplayImpl *impl, uint32_t id, wl_surface *surf, bool commit);
// Tear down a popup's Wayland objects (it stays known, to be shown again).
void popup_destroy_wayland(ViewerDisplayImpl *impl, ViewerPopup &pop);
// Tear down the Wayland objects of the popups placed on `parent_id`.
void popup_destroy_children(ViewerDisplayImpl *impl, uint32_t parent_id);
// `parent_id` was just shown: show the popups below it from their framebuffers.
void popup_show_children(ViewerDisplayImpl *impl, uint32_t parent_id);
// Show a popup's framebuffer (`pixels`, the whole surface); `rects` are the
// parts that changed (nullptr: everything).
void popup_render_frame(ViewerDisplayImpl *impl, ViewerPopup &pop, uint32_t width, uint32_t height,
                        uint32_t scale, const uint8_t *pixels,
                        const std::vector<xwm_rect> *rects = nullptr);
// XWM_MSG_POPUP_POSITION
void popup_move(ViewerDisplayImpl *impl, uint32_t id, int32_t x, int32_t y);
// A real popup's own window geometry (SURFACE_GEOMETRY), set for its next commit.
void popup_apply_geometry(ViewerDisplayImpl *impl, ViewerPopup &pop);
// XWM_MSG_POPUP_PLACE
// (parent: the protocol 25 extension; 0x0 without one)
void handle_popup_place(ViewerDisplayImpl *impl, const xwm_popup_place &m,
                        const xwm_popup_place_parent &parent);
// Set how surface `id`'s frame (w x h pixels at `scale`) shows on `surf`: its
// SURFACE_VIEWPORT with the real wp_viewporter, else at the buffer scale (1
// if the frame isn't a whole number of logical units).  Takes effect on
// surf's next commit.  True if the buffer scale changed (redraw it all).
bool apply_surface_scale(ViewerDisplayImpl *impl, uint32_t id, struct wl_surface *surf,
                         struct wp_viewport *&vp, uint32_t &buffer_scale, uint32_t w, uint32_t h,
                         uint32_t scale);
// XWM_MSG_SURFACE_STACK (the payload, validated here)
void popup_set_stack(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload);

// ---------------------------------------------------------------------------
// Clipboard and drag-and-drop — display_clipboard.cpp
// ---------------------------------------------------------------------------
// Parse a MIME list payload (xwm_sel_offer_hdr + NUL-terminated strings).
std::vector<std::string> parse_mimes(const uint8_t *payload, size_t len);
// Read a real selection for the server, or fail pending reads on replacement.
void handle_fetch(ViewerDisplayImpl *impl, xwm_msg_type reply, const std::vector<uint8_t> &payload);
void cancel_fetches(ViewerDisplayImpl *impl, xwm_msg_type reply);
// Offer the app's selection on the real compositor.
void vs_set_selection(ViewerDisplayImpl *impl, const std::vector<std::string> &mimes);
// Start a drag on the real compositor with the latest button serial.
void vs_start_dnd(ViewerDisplayImpl *impl, const std::vector<std::string> &mimes, uint32_t actions);

// ---------------------------------------------------------------------------
// Primary selection — display_primary.cpp
// ---------------------------------------------------------------------------
// Make our primary selection device on the real seat (psel_manager bound).
void primary_selection_init(ViewerDisplayImpl *impl, struct wl_seat *seat);
// Handle a PSEL_* message from the server; false for any other type.
bool primary_selection_handle(ViewerDisplayImpl *impl, uint32_t type,
                              const std::vector<uint8_t> &payload);
void primary_selection_cleanup(ViewerDisplayImpl *impl);
