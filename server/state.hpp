#pragma once

#include <wayland-server.h>
#include <stdint.h>
#include <string>
#include <vector>

struct xwm_session; // defined in session.cpp

// Pending incoming fetch: app called wl_data_offer.receive(), waiting for viewer data.
struct xwm_pending_fetch {
    int         fd; // write end of app's pipe (close after writing)
    std::string mime;
    uint64_t    viewer_id; // viewer that was sent SEL_FETCH for this request
};

struct xwm_incoming_writer; // data_device.cpp: async write of clipboard data to an app

struct xwm_state {
    struct wl_display      *display;
    uint32_t                next_serial;
    struct wl_list          surfaces; // xwm_surface_data::link
    struct wl_global       *output_global;
    struct wl_global       *seat_global;
    struct wl_resource     *seat_resource;
    struct wl_resource     *keyboard_resource;
    struct wl_resource     *pointer_resource;
    struct wl_resource     *output_resource;
    struct xwm_session     *session;                 // session manager (viewer socket)
    struct wl_event_source *frame_timer;             // 60Hz frame pacing
    struct wl_resource     *cursor_surface;          // current cursor wl_surface (or nullptr)
    struct wl_listener      cursor_surface_listener; // fires when cursor surface is destroyed
    int32_t                 cursor_hotspot_x;
    int32_t                 cursor_hotspot_y;
    uint32_t                next_surface_id = 1; // monotonic counter for surface IDs

    // Clipboard (selection)
    struct wl_resource *sel_source = nullptr; // current app clipboard source (wl_data_source)
    struct wl_list      data_devices;         // xwm_data_device::link
    // Incoming selection from real compositor (forwarded by viewer)
    std::vector<std::string> incoming_mimes;
    bool                     has_incoming_sel = false;
    // Pending receive() calls: app is waiting for data from the incoming selection
    std::vector<xwm_pending_fetch> incoming_pending;
    // Clipboard data being written (non-blocking) into apps' receive pipes
    std::vector<xwm_incoming_writer *> incoming_writers;
    size_t                             incoming_writer_bytes = 0;

    // Drag-and-drop
    struct wl_resource *dnd_source = nullptr; // current DnD source (wl_data_source)
};

static inline uint32_t xwm_next_serial(struct xwm_state *state) { return ++state->next_serial; }
