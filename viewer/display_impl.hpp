#pragma once
// Internal implementation struct shared between display.cpp and input.cpp.
// Not part of the public API — include only from viewer/ translation units.
#include <wayland-client.h>
#include "../xdg-shell-client.h"
#include <unordered_map>

struct ViewerSurface;

struct ViewerDisplayImpl {
    struct wl_display    *display   = nullptr;
    struct wl_registry   *registry  = nullptr;
    struct wl_compositor *compositor = nullptr;
    struct wl_shm        *shm       = nullptr;
    struct xdg_wm_base   *wm_base   = nullptr;

    std::unordered_map<uint32_t, ViewerSurface *> surfaces;
    // reverse map: real-compositor wl_surface* → XWM surface_id
    std::unordered_map<struct wl_surface *, uint32_t> wl_to_xwm_id;

    bool running = false;
};
