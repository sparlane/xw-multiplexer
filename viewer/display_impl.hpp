#pragma once
// Internal implementation struct shared between display.cpp and input.cpp.
// Not part of the public API — include only from viewer/ translation units.
#include <wayland-client.h>
#include "../xdg-shell-client.h"
#include <unordered_map>
#include <vector>

struct ViewerSurface;
class ViewerConnection;

// A popup rendered as a Wayland subsurface so it can extend beyond the parent bounds.
struct ViewerPopup {
    uint32_t id;
    uint32_t parent_id;
    int32_t  x, y;
    uint32_t width, height;

    // Wayland objects
    struct wl_surface    *wl_surf    = nullptr;
    struct wl_subsurface *subsurface = nullptr;
    struct wl_shm_pool   *shm_pool   = nullptr;
    struct wl_buffer     *buffer     = nullptr;
    void                 *shm_data   = nullptr;
    size_t                shm_size   = 0;
    int                   shm_fd     = -1;
};

struct ViewerDisplayImpl {
    struct wl_display       *display       = nullptr;
    struct wl_registry      *registry      = nullptr;
    struct wl_compositor    *compositor    = nullptr;
    struct wl_subcompositor *subcompositor = nullptr;
    struct wl_shm           *shm          = nullptr;
    struct xdg_wm_base      *wm_base      = nullptr;

    // Pointer and cursor state
    struct wl_pointer    *pointer   = nullptr;
    struct wl_seat       *seat      = nullptr;
    struct wl_surface    *cursor_surf   = nullptr;
    struct wl_buffer     *cursor_buf    = nullptr;
    void                 *cursor_shm    = nullptr;
    size_t                cursor_size   = 0;
    int                   cursor_fd     = -1;
    uint32_t              cursor_width  = 0;
    uint32_t              cursor_height = 0;
    uint32_t              pointer_serial = 0;
    uint32_t              last_button_serial = 0;
    ViewerConnection     *conn       = nullptr;

    std::unordered_map<uint32_t, ViewerSurface *> surfaces;
    // reverse map: real-compositor wl_surface* → XWM surface_id
    std::unordered_map<struct wl_surface *, uint32_t> wl_to_xwm_id;
    // Popup overlays keyed by server surface_id
    std::unordered_map<uint32_t, ViewerPopup> popups;

    bool running = false;
};
