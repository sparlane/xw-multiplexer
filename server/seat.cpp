#include "seat.hpp"
#include "state.hpp"
#include "compositor.hpp"
#include "session.hpp"
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
#include <algorithm>
#include <iostream>

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------

// The built-in keymap until a viewer reports its own.
static std::string default_keymap()
{
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return {};
    struct xkb_rule_names names = {
        .rules   = "evdev",
        .model   = "pc105",
        .layout  = "us",
        .variant = "",
        .options = "",
    };
    struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    std::string        out;
    if (km) {
        if (char *str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1)) {
            out = str;
            free(str);
        }
        xkb_keymap_unref(km);
    }
    xkb_context_unref(ctx);
    return out;
}

// A sealed-size memfd holding the keymap text plus its NUL.
static int create_keymap_fd(const std::string &keymap, size_t *size_out)
{
    if (keymap.empty()) return -1;
    size_t len = keymap.size() + 1;
    int    fd  = memfd_create("xwm-keymap", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)len) < 0) {
        close(fd);
        return -1;
    }
    void *ptr = mmap(nullptr, len, PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return -1;
    }
    memcpy(ptr, keymap.c_str(), len);
    munmap(ptr, len);
    *size_out = len;
    return fd;
}

static void send_keymap(struct xwm_state *state, wl_resource *kbd)
{
    size_t size = 0;
    int    fd   = create_keymap_fd(state->keymap, &size);
    if (fd >= 0) {
        wl_keyboard_send_keymap(kbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)size);
        close(fd);
    }
    if (wl_resource_get_version(kbd) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
        wl_keyboard_send_repeat_info(kbd, state->repeat_rate, state->repeat_delay);
}

static void keyboard_release(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static const struct wl_keyboard_interface keyboard_implementation = {
    .release = keyboard_release,
};

static void keyboard_resource_destroy(wl_resource *res)
{
    struct xwm_state *state = (struct xwm_state *)wl_resource_get_user_data(res);
    wl_list_remove(wl_resource_get_link(res));
    if (state && state->keyboard_resource == res) state->keyboard_resource = nullptr;
}

// ---------------------------------------------------------------------------
// Pointer
// ---------------------------------------------------------------------------

static void on_cursor_surface_destroy(struct wl_listener *listener, void *)
{
    struct xwm_state *state = wl_container_of(listener, state, cursor_surface_listener);
    state->cursor_surface   = nullptr;
    // Reset link so the next pointer_set_cursor call can safely call wl_list_remove
    wl_list_init(&state->cursor_surface_listener.link);
}

static void pointer_set_cursor(wl_client *, wl_resource *res, uint32_t, wl_resource *surface_res,
                               int32_t hotspot_x, int32_t hotspot_y)
{
    struct xwm_state *state = (struct xwm_state *)wl_resource_get_user_data(res);

    // Detach listener from old cursor surface and clear its role
    if (state->cursor_surface) {
        wl_list_remove(&state->cursor_surface_listener.link);
        wl_list_init(&state->cursor_surface_listener.link);
        auto *old = surface_data_from_resource(state->cursor_surface);
        if (old) old->role = XWM_SURFACE_ROLE_NONE;
    }

    state->cursor_surface   = surface_res; // nullptr = hide cursor
    state->cursor_hotspot_x = hotspot_x;
    state->cursor_hotspot_y = hotspot_y;

    // Mark new surface as cursor and broadcast if it already has pixels
    if (surface_res) {
        state->cursor_surface_listener.notify = on_cursor_surface_destroy;
        wl_resource_add_destroy_listener(surface_res, &state->cursor_surface_listener);

        auto *d = surface_data_from_resource(surface_res);
        if (d) {
            d->role = XWM_SURFACE_ROLE_CURSOR;
            if (!d->snapshot.empty()) session_send_cursor(state, d, hotspot_x, hotspot_y);
        }
    }
}

static void pointer_release(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void pointer_resource_destroy(wl_resource *res)
{
    struct xwm_state *state = (struct xwm_state *)wl_resource_get_user_data(res);
    if (state && state->pointer_resource == res) state->pointer_resource = nullptr;
}

static const struct wl_pointer_interface pointer_implementation = {
    .set_cursor = pointer_set_cursor,
    .release    = pointer_release,
};

// ---------------------------------------------------------------------------
// Seat
// ---------------------------------------------------------------------------

static void seat_get_pointer(wl_client *client, wl_resource *seat_res, uint32_t id)
{
    struct xwm_state *state = (struct xwm_state *)wl_resource_get_user_data(seat_res);

    auto *res = wl_resource_create(client, &wl_pointer_interface,
                                   std::min((uint32_t)wl_resource_get_version(seat_res), 9U), id);
    wl_resource_set_implementation(res, &pointer_implementation, state, pointer_resource_destroy);
    state->pointer_resource = res;
}

static void seat_get_keyboard(wl_client *client, wl_resource *seat_res, uint32_t id)
{
    struct xwm_state *state = (struct xwm_state *)wl_resource_get_user_data(seat_res);

    auto *res = wl_resource_create(client, &wl_keyboard_interface,
                                   std::min((uint32_t)wl_resource_get_version(seat_res), 9U), id);
    wl_resource_set_implementation(res, &keyboard_implementation, state, keyboard_resource_destroy);
    wl_list_insert(&state->keyboard_resources, wl_resource_get_link(res));
    state->keyboard_resource = res;

    send_keymap(state, res);
}

static void seat_get_touch(wl_client *, wl_resource *, uint32_t) {}

static void seat_release(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static const struct wl_seat_interface seat_implementation = {
    .get_pointer  = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch    = seat_get_touch,
    .release      = seat_release,
};

static void seat_resource_destroy(wl_resource *res)
{
    struct xwm_state *state = (struct xwm_state *)wl_resource_get_user_data(res);
    if (state && state->seat_resource == res) state->seat_resource = nullptr;
}

static void seat_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct xwm_state *state = (struct xwm_state *)data;

    uint32_t v   = std::min(version, 9u);
    auto    *res = wl_resource_create(client, &wl_seat_interface, v, id);
    wl_resource_set_implementation(res, &seat_implementation, state, seat_resource_destroy);
    state->seat_resource = res;

    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);

    if (v >= 2) wl_seat_send_name(res, "xwm-seat");

    std::cout << "seat: bound version=" << v << std::endl;
}

void seat_global_create(struct xwm_state *state)
{
    wl_list_init(&state->cursor_surface_listener.link);
    wl_list_init(&state->keyboard_resources);
    state->default_keymap = default_keymap();
    state->keymap         = state->default_keymap;
    state->seat_global = wl_global_create(state->display, &wl_seat_interface, 9, state, seat_bind);
}

// ---------------------------------------------------------------------------
// Event dispatch helpers (called from session when input arrives)
// ---------------------------------------------------------------------------

void seat_send_key(struct xwm_state *state, uint32_t time_ms, uint32_t key, uint32_t key_state)
{
    if (!state->keyboard_resource) return;
    uint32_t serial = xwm_next_serial(state);
    wl_keyboard_send_key(state->keyboard_resource, serial, time_ms, key, key_state);
}

void seat_send_modifiers(struct xwm_state *state, uint32_t depressed, uint32_t latched,
                         uint32_t locked, uint32_t group)
{
    if (!state->keyboard_resource) return;
    uint32_t serial = xwm_next_serial(state);
    wl_keyboard_send_modifiers(state->keyboard_resource, serial, depressed, latched, locked, group);
}

static struct wl_resource *find_surface_by_id(struct xwm_state *state, uint32_t surface_id)
{
    xwm_surface_data *surf;
    wl_list_for_each(surf, &state->surfaces, link)
    {
        if (surf->id == surface_id) return surf->self;
    }
    return nullptr;
}

void seat_send_pointer_enter(struct xwm_state *state, uint32_t surface_id, wl_fixed_t sx,
                             wl_fixed_t sy)
{
    if (!state->pointer_resource) return;
    struct wl_resource *surface = find_surface_by_id(state, surface_id);
    if (!surface) return;
    uint32_t serial = xwm_next_serial(state);
    wl_pointer_send_enter(state->pointer_resource, serial, surface, sx, sy);
    if (wl_resource_get_version(state->pointer_resource) >= 5)
        wl_pointer_send_frame(state->pointer_resource);
}

void seat_send_pointer_leave(struct xwm_state *state, uint32_t surface_id)
{
    if (!state->pointer_resource) return;
    struct wl_resource *surface = find_surface_by_id(state, surface_id);
    if (!surface) return;
    uint32_t serial = xwm_next_serial(state);
    wl_pointer_send_leave(state->pointer_resource, serial, surface);
    if (wl_resource_get_version(state->pointer_resource) >= 5)
        wl_pointer_send_frame(state->pointer_resource);
}

void seat_send_pointer_axis(struct xwm_state *state, uint32_t time_ms, uint32_t axis,
                            wl_fixed_t value)
{
    if (!state->pointer_resource) return;
    wl_pointer_send_axis(state->pointer_resource, time_ms, axis, value);
    if (wl_resource_get_version(state->pointer_resource) >= 5)
        wl_pointer_send_frame(state->pointer_resource);
}

void seat_send_pointer_motion(struct xwm_state *state, uint32_t time_ms, wl_fixed_t sx,
                              wl_fixed_t sy)
{
    if (!state->pointer_resource) return;
    wl_pointer_send_motion(state->pointer_resource, time_ms, sx, sy);
    if (wl_resource_get_version(state->pointer_resource) >= 5)
        wl_pointer_send_frame(state->pointer_resource);
}

void seat_send_pointer_button(struct xwm_state *state, uint32_t time_ms, uint32_t button,
                              uint32_t button_state)
{
    if (!state->pointer_resource) return;
    uint32_t serial = xwm_next_serial(state);
    wl_pointer_send_button(state->pointer_resource, serial, time_ms, button, button_state);
    if (wl_resource_get_version(state->pointer_resource) >= 5)
        wl_pointer_send_frame(state->pointer_resource);
}

void seat_set_keyboard_focus(struct xwm_state *state, struct wl_resource *surface)
{
    if (!state->keyboard_resource) return;
    uint32_t        serial = xwm_next_serial(state);
    struct wl_array empty;
    wl_array_init(&empty);
    wl_keyboard_send_enter(state->keyboard_resource, serial, surface, &empty);
    wl_array_release(&empty);
}
std::string seat_normalize_keymap(const char *text)
{
    // Compile it: never hand apps a keymap xkbcommon can't parse.  The
    // re-serialised form is what apps get.
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return {};
    struct xkb_keymap *km = xkb_keymap_new_from_string(ctx, text, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                       XKB_KEYMAP_COMPILE_NO_FLAGS);
    std::string        normalized;
    if (km) {
        if (char *str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1)) {
            normalized = str;
            free(str);
        }
        xkb_keymap_unref(km);
    }
    xkb_context_unref(ctx);
    return normalized;
}

void seat_set_keymap(struct xwm_state *state, const std::string &keymap, int32_t repeat_rate,
                     int32_t repeat_delay)
{
    // Keep repeat settings within what any real keyboard would use, so a
    // misbehaving viewer can't make apps flood themselves with repeats.
    repeat_rate  = std::clamp(repeat_rate, 0, 1000);   // keys per second
    repeat_delay = std::clamp(repeat_delay, 0, 10000); // ms
    if (keymap.empty() || (keymap == state->keymap && repeat_rate == state->repeat_rate &&
                           repeat_delay == state->repeat_delay))
        return;
    state->keymap       = keymap;
    state->repeat_rate  = repeat_rate;
    state->repeat_delay = repeat_delay;

    wl_resource *kbd;
    wl_resource_for_each(kbd, &state->keyboard_resources) send_keymap(state, kbd);
    std::cout << "seat: keymap updated (" << state->keymap.size() << " bytes, repeat "
              << repeat_rate << "/s after " << repeat_delay << "ms)\n";
}
