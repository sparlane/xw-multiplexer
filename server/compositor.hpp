#pragma once

#include <wayland-server.h>
#include <pixman.h>
#include <stdint.h>
#include <vector>
#include <string>
#include "../common/wire.hpp"

struct xwm_state;
struct xwm_subsurface_data;

// The live surface with this id, or nullptr.
struct xwm_surface_data *compositor_surface(const struct xwm_state *state, uint32_t id);

// Called by the 60Hz frame timer to fire pending frame callbacks
void compositor_tick(struct xwm_state *state);

// Start the frame pacing timer: compositor_tick at 60Hz while a viewer is
// attached, every state->idle_frame_interval_ms otherwise.
void compositor_start_frame_timer(struct xwm_state *state);

// A viewer connected: back to 60Hz at once (the idle wait may be long).
void compositor_viewer_attached(struct xwm_state *state);

// Pending/current double-buffer state for a wl_surface
struct xwm_surface_pending {
    // wl_buffer resource (nullptr = detach, or the client destroyed it:
    // buffer_destroy clears it).  Set with set_buffer in compositor.cpp.
    wl_resource *buffer = nullptr;
    wl_listener  buffer_destroy{};
    bool         has_buffer = false;
    int32_t      attach_x = 0, attach_y = 0;
    // wl_callback resources (wl_resource_get_link), each unlinked by its
    // destructor: all of them fire, and a callback destroyed first (client
    // teardown) is never destroyed twice.  Initialised in create_surface.
    struct wl_list frame_callbacks;
    // wp_presentation_feedback resources, the same way (presentation.cpp).
    struct wl_list presentation_feedback;
    // Damage accumulated since the last commit, kept in the coordinate space
    // the client used: wl_surface.damage (surface) or .damage_buffer (buffer).
    struct damage_rect {
        int32_t x, y, w, h;
    };
    std::vector<damage_rect> damage;                  // buffer coordinates
    std::vector<damage_rect> surface_damage;          // surface coordinates
    bool                     damage_overflow = false; // too many rects: treat as full

    // Double-buffered buffer scale and transform (wl_surface v3+)
    int32_t buffer_scale     = 1;
    int32_t buffer_transform = WL_OUTPUT_TRANSFORM_NORMAL;

    // Double-buffered input region, surface coordinates.  In `pending`,
    // input_set says set_input_region was called since the last commit.
    bool                        input_set      = false;
    bool                        input_infinite = true; // NULL region: the whole surface
    std::vector<pixman_box32_t> input_boxes;

    // Double-buffered wp_viewport state (viewporter.cpp): the source rect in
    // buffer coordinates divided by the buffer scale (vp_src_w -1: unset),
    // and the destination size (-1: unset).
    wl_fixed_t vp_src_x = 0, vp_src_y = 0, vp_src_w = -1, vp_src_h = -1;
    int32_t    vp_dst_w = -1, vp_dst_h = -1;
};

// More damage rects than this in one commit are treated as full damage, so a
// client can't make the compositor do unbounded region work.
static constexpr size_t XWM_MAX_DAMAGE_RECTS = 256;

// A wl_region with more rectangles than this is replaced by its bounding box
// (an input region then over-approximates, which is harmless).
static constexpr int XWM_MAX_REGION_RECTS = (int)XWM_MAX_INPUT_REGION_RECTS;

struct xwm_surface_data {
    wl_resource   *self;
    uint32_t       id = 0; // stable monotonic surface ID (assigned at create time)
    xwm_state     *state;
    struct wl_list link; // in state->surfaces

    xwm_surface_pending pending;
    xwm_surface_pending current;
    // A synchronized sub-surface's commits accumulate here and are applied
    // with its parent's state (wl_subsurface.set_sync).
    xwm_surface_pending cached;
    bool                has_cache = false;

    // Last committed pixel snapshot (ARGB8888/XRGB8888), tightly packed
    // (snapshot_width*4 bytes per row) and cropped to the window geometry.
    std::vector<uint8_t> snapshot;
    int32_t              snapshot_width  = 0;
    int32_t              snapshot_height = 0;
    uint32_t             snapshot_format = 0;
    int32_t              snapshot_crop_x = 0; // buffer offset of the snapshot's origin
    int32_t              snapshot_crop_y = 0;
    uint64_t             snapshot_gen    = 0; // bumped for each new snapshot sent to viewers
    int32_t              snapshot_scale  = 1; // buffer scale of the snapshot
    // With a wp_viewport (snapshot_vp): the snapshot is the whole buffer, and
    // viewers show snapshot_viewport (SURFACE_VIEWPORT).  The image's origin
    // is at snapshot_origin_* in surface coordinates.  For viewers that don't
    // know viewports (whole buffer at scale 1), surface = vp_o + pixel * vp_k.
    bool                 snapshot_vp = false;
    xwm_surface_viewport snapshot_viewport{};
    int32_t              snapshot_origin_x = 0, snapshot_origin_y = 0;
    double               vp_ox = 0, vp_oy = 0, vp_kx = 1, vp_ky = 1;
    wl_resource         *viewport         = nullptr; // its wp_viewport, if any
    wl_resource         *fractional_scale = nullptr; // its wp_fractional_scale_v1, if any
    bool                 entered          = false;   // wl_surface.enter sent

    // The wl_subsurface giving this surface its role, and those it is the
    // parent of.  Each side clears the other's pointer when it goes, so a
    // wl_subsurface outliving either surface is inert.
    xwm_subsurface_data               *subsurface = nullptr;
    std::vector<xwm_subsurface_data *> child_subsurfaces;
    // Their stacking order, bottom to top, nullptr standing for this
    // surface (wl_subsurface.place_above/below change `stack_pending`; this
    // surface's commit applies it).  `restacked` once it isn't simply
    // creation order above this surface: viewers are then told.
    std::vector<xwm_subsurface_data *> stack{nullptr}, stack_pending{nullptr};
    bool                               restacked = false;

    // Linked xdg_surface resource for the top-level role, if any.
    wl_resource *xdg_surface_res = nullptr;

    // Surface role and popup positioning
    xwm_surface_role role = XWM_SURFACE_ROLE_NONE;
    std::string      title;
    std::string      app_id;
    uint32_t         popup_parent = 0; // parent surface_id for POPUP role
    int32_t          popup_x      = 0;
    int32_t          popup_y      = 0;
    // popup_x/y relative to the parent's window geometry (xdg_popup) rather
    // than its surface origin (wl_subsurface)
    bool popup_geom_relative = false;

    // A toplevel's parent toplevel (xdg_toplevel.set_parent; 0: none), sent
    // to viewers as SURFACE_PARENT
    uint32_t toplevel_parent = 0;
    // The zxdg_toplevel_decoration_v1 mode the app was told (0: it has no
    // decoration object), sent to viewers as SURFACE_DECORATION
    uint32_t decoration_mode = 0;
    // Window geometry from xdg_surface.set_window_geometry (wgeom_w==0 means not set)
    int32_t wgeom_x = 0;
    int32_t wgeom_y = 0;
    int32_t wgeom_w = 0;
    int32_t wgeom_h = 0;

    // A toplevel's committed size limits (xdg_toplevel.set_min/max_size,
    // logical; 0: none)
    int32_t min_w = 0, min_h = 0, max_w = 0, max_h = 0;

    // True once SURFACE_NEW has been broadcast to viewers (prevents double-announce)
    bool announced = false;

    // Input region as last sent to viewers (image coordinates); invalid
    // until sent after an announce.  See surface_viewer_input_region.
    bool                         viewer_input_valid    = false;
    bool                         viewer_input_infinite = true;
    std::vector<xwm_region_rect> viewer_input;

    // A toplevel's window geometry as last sent to viewers (image
    // coordinates); invalid until sent after an announce.
    bool                 viewer_geom_valid = false;
    xwm_surface_geometry viewer_geom{};
    // Likewise its size limits (SURFACE_SIZE_LIMITS; viewers start with none)
    bool                    viewer_limits_valid = false;
    xwm_surface_size_limits viewer_limits{};

    // XWM_HOLD_BUFFERS: the buffer copied last, released by the next commit
    // with a buffer (or when the surface or the buffer goes).
    wl_resource *held_buffer = nullptr;
    wl_listener  held_buffer_destroy{};
};

void compositor_global_create(struct xwm_state *state);

// A client bound a new wl_output: send wl_surface.enter for its surfaces that
// are already showing content.
void compositor_send_enter_for_output(struct xwm_state *state, struct wl_resource *output_res);
void subcompositor_global_create(struct xwm_state *state);

// Where a popup/subsurface goes relative to its parent's image as viewers
// have it (cropped to the parent's window geometry; see surface_commit).
void surface_popup_viewer_pos(struct xwm_state *state, const xwm_surface_data *surf, int32_t *x,
                              int32_t *y);

// The offset from a popup's own coordinates (relative to its parent's window
// geometry, or surface for a subsurface) to its parent's image in viewers:
// image = popup + offset.
void surface_popup_image_offset(struct xwm_state *state, const xwm_surface_data *surf, int64_t *dx,
                                int64_t *dy);

// Called on every wl_surface.commit of a surface with an xdg_surface.
void xdg_shell_surface_committed(struct wl_resource *xdg_surface_res);
// A commit of the surface, before its buffer is read: the pending window
// geometry (wgeom_*) and a toplevel's size limits (min_* / max_*; or
// invalid_size if min > max) take effect.
void xdg_shell_apply_pending(struct wl_resource *xdg_surface_res);

// The surface's input region in its viewer image's logical coordinates
// (translated by the crop and clipped to the image).  Returns false for "the
// whole surface".
bool surface_viewer_input_region(const xwm_surface_data *surf, std::vector<xwm_region_rect> *out);

// Send the surface's input region to viewers if it differs from what they
// have (or they have nothing since it was announced).
void surface_update_viewer_input(struct xwm_state *state, xwm_surface_data *surf);
// Tell viewers a toplevel's window geometry (SURFACE_GEOMETRY) if it changed
// since they were last told.
void surface_update_viewer_geometry(struct xwm_state *state, xwm_surface_data *surf);
// Likewise its size limits (SURFACE_SIZE_LIMITS).
void surface_update_viewer_size_limits(struct xwm_state *state, xwm_surface_data *surf);

// Returns surface data from a wl_surface resource
xwm_surface_data *surface_data_from_resource(struct wl_resource *surface_res);

// Viewer image coordinates (the units a viewer shows the image in; it knows
// SURFACE_VIEWPORT if `viewports`) → surface coordinates.
void surface_from_image(const xwm_surface_data *surf, bool viewports, wl_fixed_t *x, wl_fixed_t *y);

// The surface ids of `surf`'s stacking order (SURFACE_STACK), bottom to top,
// with its own id where it is.  At most XWM_MAX_STACK_ENTRIES.
std::vector<uint32_t> surface_stack_ids(const xwm_surface_data *surf);
