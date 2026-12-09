#pragma once

#include <wayland-server.h>
#include <stdint.h>
#include <string>
#include <unordered_map>
#include <vector>

struct xwm_session; // defined in session.cpp

// The two selections apps can set and paste from.
enum xwm_sel_kind : uint8_t {
    XWM_SEL_CLIPBOARD = 0, // wl_data_device (SEL_* messages)
    XWM_SEL_PRIMARY   = 1, // zwp_primary_selection_device_v1 (PSEL_* messages)
};

// Pending incoming fetch: an app called receive() on an offer of the real
// compositor's selection and waits for the viewer's data.
struct xwm_pending_fetch {
    int          fd; // write end of app's pipe (close after writing)
    std::string  mime;
    uint64_t     viewer_id; // viewer that was sent SEL_FETCH / PSEL_FETCH for this request
    xwm_sel_kind kind = XWM_SEL_CLIPBOARD;
};

struct xwm_incoming_writer; // data_device.cpp: async write of clipboard data to an app

// A serial sent with an input event, kept so requests that must follow user
// input can be checked against it (seat_*_serial_ok in seat.cpp).
enum xwm_serial_kind : uint8_t {
    XWM_SERIAL_POINTER_ENTER  = 1 << 0,
    XWM_SERIAL_BUTTON_PRESS   = 1 << 1,
    XWM_SERIAL_KEY            = 1 << 2,
    XWM_SERIAL_KEYBOARD_ENTER = 1 << 3,
};
struct xwm_input_serial {
    uint32_t          serial;
    struct wl_client *client;
    uint8_t           kind; // xwm_serial_kind
};
static constexpr size_t XWM_INPUT_SERIALS = 64; // recent input serials remembered

// A button press still held, with the serial its client was sent (one per
// wl_pointer of the client): what move/resize/start_drag must quote.
struct xwm_held_press {
    uint32_t          button;
    uint32_t          serial;
    struct wl_client *client;
};
// The latest wl_pointer.enter serial sent on one wl_pointer (set_cursor).
struct xwm_pointer_enter {
    struct wl_resource *pointer;
    uint32_t            serial;
};
struct xwm_client_watch; // seat.cpp: drops a client's serials when it goes

// What the session's single wl_output advertises.  Follows the primary
// viewer's real output (XWM_MSG_VIEWER_OUTPUT); these are the defaults until
// a viewer reports one.
struct xwm_output_info {
    int32_t     width          = 1920;
    int32_t     height         = 1080;
    int32_t     refresh_mhz    = 60000;
    int32_t     scale          = 1;
    int32_t     scale120       = 120; // fractional scale, in 120ths (wp_fractional_scale_v1)
    int32_t     phys_width_mm  = 527;
    int32_t     phys_height_mm = 296;
    std::string make           = "xwm";
    std::string model          = "virtual";

    bool operator==(const xwm_output_info &o) const
    {
        return width == o.width && height == o.height && refresh_mhz == o.refresh_mhz &&
               scale == o.scale && scale120 == o.scale120 && phys_width_mm == o.phys_width_mm &&
               phys_height_mm == o.phys_height_mm && make == o.make && model == o.model;
    }
    bool operator!=(const xwm_output_info &o) const { return !(*this == o); }
};

struct xwm_state {
    struct wl_display *display;
    bool               allow_run = true; // viewers may start programs (XWM_MSG_RUN)
    uint32_t           next_serial;
    struct wl_list     surfaces; // xwm_surface_data::link
    // The same surfaces by id (compositor_surface)
    std::unordered_map<uint32_t, struct xwm_surface_data *> surfaces_by_id;
    struct wl_global                                       *output_global;
    struct wl_global                                       *seat_global;
    struct wl_list pointer_resources; // every wl_pointer (resource links)
    // Input focus.  Events go to every wl_keyboard / wl_pointer of the focused
    // surface's client; the listeners clear focus when the surface is destroyed.
    struct wl_resource   *keyboard_focus = nullptr;
    struct wl_listener    keyboard_focus_listener;
    struct wl_resource   *pointer_focus = nullptr;
    struct wl_listener    pointer_focus_listener;
    uint32_t              mods_depressed = 0, mods_latched = 0, mods_locked = 0, mods_group = 0;
    std::vector<uint32_t> keys_down;    // held keys (evdev codes), reported in enter
    std::vector<uint32_t> buttons_down; // held buttons: an implicit pointer grab
    wl_fixed_t            pointer_x = 0, pointer_y = 0; // last position, focus-surface coords
    uint32_t              grab_pending_surface = 0;     // enter deferred by the grab
    std::vector<xwm_input_serial>   input_serials;      // keys/button presses, newest last
    std::vector<xwm_held_press>     held_presses;       // presses of buttons_down
    std::vector<xwm_pointer_enter>  pointer_enters;     // current pointer focus, per wl_pointer
    std::vector<xwm_client_watch *> client_watches;     // clients with remembered serials
    wl_fixed_t                      grab_pending_x = 0, grab_pending_y = 0;
    struct wl_list                  output_resources;   // every bound wl_output (resource links)
    xwm_output_info                 output;             // what they advertise
    struct wl_list                  keyboard_resources; // every wl_keyboard (resource links)
    std::string                     keymap;             // XKB_V1 text sent to keyboards (no NUL)
    std::string                     default_keymap;     // built-in keymap (us)
    int32_t                         repeat_rate  = 25;  // keys/s
    int32_t                         repeat_delay = 600; // ms
    struct xwm_session             *session;            // session manager (viewer socket)
    struct wl_event_source         *frame_timer;        // frame pacing (compositor_tick)
    // Frame callback interval while no viewer is attached
    // (XWM_IDLE_FRAME_INTERVAL_MS; 16 means no throttling)
    int idle_frame_interval_ms = 1000;
    // XWM_HOLD_BUFFERS=1: keep each client buffer until the next commit
    // replaces it (or the surface goes), as most compositors do, instead of
    // releasing it once copied.  For testing clients' buffer handling.
    bool                hold_buffers     = false;
    uint64_t            frame_seq        = 0;     // frame ticks so far (wp_presentation's sequence)
    bool                frame_timer_idle = false; // the timer is waiting the idle interval
    struct wl_resource *cursor_surface;           // current cursor wl_surface (or nullptr)
    struct wl_listener  cursor_surface_listener;  // fires when cursor surface is destroyed
    int32_t             cursor_hotspot_x;
    int32_t             cursor_hotspot_y;
    uint32_t            cursor_shape    = 0; // wp_cursor_shape_v1 shape in use (0: none)
    uint32_t            next_surface_id = 1; // monotonic counter for surface IDs

    // Clipboard (selection)
    struct wl_resource *sel_source = nullptr; // current app clipboard source (wl_data_source)
    struct wl_list      data_devices;         // xwm_data_device::link
    // Incoming selection from real compositor (forwarded by viewer)
    std::vector<std::string> incoming_mimes;
    bool                     has_incoming_sel = false;
    // Primary selection (primary_selection.cpp): the app's source, the
    // devices, and the real compositor's selection (forwarded by the viewer)
    struct wl_resource *psel_source = nullptr; // zwp_primary_selection_source_v1
    struct wl_list      primary_devices;       // psel_device::link
    struct wl_list      fractional_scales;     // wp_fractional_scale_v1 resources
    struct wl_list      decorations;           // xwm_decoration::link (decoration.cpp)
    // The primary viewer's real compositor draws server-side decorations
    // (VIEWER_FEATURES); kept while there is no primary viewer
    bool                     ssd_available = false;
    std::vector<std::string> incoming_primary_mimes;
    // Pending receive() calls (both selections): an app waits for data from the incoming selection
    std::vector<xwm_pending_fetch> incoming_pending;
    // Clipboard data being written (non-blocking) into apps' receive pipes
    std::vector<xwm_incoming_writer *> incoming_writers;
    size_t                             incoming_writer_bytes = 0;

    // Drag-and-drop
    struct wl_resource *dnd_source = nullptr; // current DnD source (wl_data_source)

    // xdg_wm_base liveness pings (xdg_shell.cpp)
    struct wl_list          wm_bases; // xwm_wm_base::link
    struct wl_event_source *ping_timer       = nullptr;
    int                     ping_interval_ms = 5000; // XWM_PING_INTERVAL_MS
};

static inline uint32_t xwm_next_serial(struct xwm_state *state) { return ++state->next_serial; }
