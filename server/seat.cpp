#include "seat.hpp"
#include "../common/log.hpp"
#include "state.hpp"
#include "compositor.hpp"
#include "session.hpp"
#include "data_device.hpp"
#include "primary_selection.hpp"
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>
#include <string.h>
#include <algorithm>
#include <iostream>

// Remembered serials name their client; when a client goes, its records go
// with it (a new client could otherwise get the same wl_client address and
// quote serials it was never sent).
struct xwm_client_watch {
    struct wl_listener listener;
    struct xwm_state  *state;
    struct wl_client  *client;
};

static void on_client_gone(struct wl_listener *listener, void *)
{
    xwm_client_watch *w      = wl_container_of(listener, w, listener);
    xwm_state        *state  = w->state;
    wl_client        *client = w->client;
    auto              gone   = [client](const auto &e) { return e.client == client; };
    auto             &ring   = state->input_serials;
    ring.erase(std::remove_if(ring.begin(), ring.end(), gone), ring.end());
    auto &held = state->held_presses;
    held.erase(std::remove_if(held.begin(), held.end(), gone), held.end());
    auto &ws = state->client_watches;
    ws.erase(std::remove(ws.begin(), ws.end(), w), ws.end());
    wl_list_remove(&w->listener.link);
    delete w;
}

static void watch_client(struct xwm_state *state, wl_client *client)
{
    for (auto *w : state->client_watches)
        if (w->client == client) return;
    auto *w            = new xwm_client_watch{};
    w->state           = state;
    w->client          = client;
    w->listener.notify = on_client_gone;
    wl_client_add_destroy_listener(client, &w->listener);
    state->client_watches.push_back(w);
}

// Take a serial for an input event sent on `res`, remembering it.
static uint32_t input_serial(struct xwm_state *state, wl_resource *res, uint8_t kind)
{
    uint32_t   serial = xwm_next_serial(state);
    wl_client *client = wl_resource_get_client(res);
    if (kind == XWM_SERIAL_POINTER_ENTER) {
        // Only the latest enter on each wl_pointer counts (set_cursor).
        auto &pe = state->pointer_enters;
        pe.erase(std::remove_if(pe.begin(), pe.end(),
                                [res](const xwm_pointer_enter &e) { return e.pointer == res; }),
                 pe.end());
        pe.push_back({res, serial});
        return serial;
    }
    watch_client(state, client);
    if (kind == XWM_SERIAL_KEYBOARD_ENTER) return serial; // not user input
    auto &ring = state->input_serials;
    if (ring.size() >= XWM_INPUT_SERIALS) ring.erase(ring.begin());
    ring.push_back({serial, client, kind});
    return serial;
}

// The held buttons changed: forget presses that are no longer held.
static void sync_held_presses(struct xwm_state *state)
{
    auto &held = state->held_presses;
    auto &down = state->buttons_down;
    held.erase(std::remove_if(held.begin(), held.end(),
                              [&](const xwm_held_press &h) {
                                  return std::find(down.begin(), down.end(), h.button) ==
                                         down.end();
                              }),
               held.end());
}

bool seat_cursor_serial_ok(struct xwm_state *state, struct wl_resource *pointer, uint32_t serial)
{
    if (!state->pointer_focus ||
        wl_resource_get_client(state->pointer_focus) != wl_resource_get_client(pointer))
        return false;
    for (const auto &e : state->pointer_enters)
        if (e.pointer == pointer) return e.serial == serial;
    return false;
}

bool seat_grab_serial_ok(struct xwm_state *state, struct wl_client *client, uint32_t serial)
{
    for (const auto &h : state->held_presses)
        if (h.serial == serial && h.client == client) return true;
    return false;
}

bool seat_input_serial_ok(struct xwm_state *state, struct wl_client *client, uint32_t serial)
{
    for (const auto &e : state->input_serials)
        if (e.serial == serial && e.client == client &&
            (e.kind & (XWM_SERIAL_BUTTON_PRESS | XWM_SERIAL_KEY)))
            return true;
    return false;
}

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

// wl_keyboard.enter for the focused surface, then the current modifiers (the
// protocol requires a modifiers event after enter).
static void send_keyboard_enter(struct xwm_state *state, wl_resource *kbd)
{
    // Keys already held are reported, so the app knows about them before
    // their release arrives.
    struct wl_array keys;
    wl_array_init(&keys);
    for (uint32_t k : state->keys_down) {
        auto *slot = (uint32_t *)wl_array_add(&keys, sizeof(uint32_t));
        if (slot) *slot = k;
    }
    wl_keyboard_send_enter(kbd, input_serial(state, kbd, XWM_SERIAL_KEYBOARD_ENTER),
                           state->keyboard_focus, &keys);
    wl_array_release(&keys);
    wl_keyboard_send_modifiers(kbd, xwm_next_serial(state), state->mods_depressed,
                               state->mods_latched, state->mods_locked, state->mods_group);
}

static void keyboard_release(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static const struct wl_keyboard_interface keyboard_implementation = {
    .release = keyboard_release,
};

static void keyboard_resource_destroy(wl_resource *res)
{
    wl_list_remove(wl_resource_get_link(res));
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

// The current cursor surface stops being one (set_cursor or a shape replaces it).
static void detach_cursor_surface(struct xwm_state *state)
{
    if (!state->cursor_surface) return;
    wl_list_remove(&state->cursor_surface_listener.link);
    wl_list_init(&state->cursor_surface_listener.link);
    auto *old = surface_data_from_resource(state->cursor_surface);
    if (old) old->role = XWM_SURFACE_ROLE_NONE;
}

static void pointer_set_cursor(wl_client *, wl_resource *res, uint32_t serial,
                               wl_resource *surface_res, int32_t hotspot_x, int32_t hotspot_y)
{
    struct xwm_state *state = (struct xwm_state *)wl_resource_get_user_data(res);
    // Only the pointer-focused client, with the serial of its latest enter
    // (wl_pointer.set_cursor: otherwise the request is ignored).
    if (!seat_cursor_serial_ok(state, res, serial)) return;

    detach_cursor_surface(state);
    state->cursor_shape     = 0;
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
    } else {
        session_send_cursor(state, nullptr, 0, 0); // hidden
    }
}

void seat_set_cursor_shape(struct xwm_state *state, uint32_t shape)
{
    detach_cursor_surface(state);
    state->cursor_surface = nullptr;
    state->cursor_shape   = shape;
    session_send_cursor_shape(state, shape);
}

static void pointer_release(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void pointer_resource_destroy(wl_resource *res)
{
    auto *state = (struct xwm_state *)wl_resource_get_user_data(res);
    auto &pe    = state->pointer_enters;
    pe.erase(std::remove_if(pe.begin(), pe.end(),
                            [res](const xwm_pointer_enter &e) { return e.pointer == res; }),
             pe.end());
    wl_list_remove(wl_resource_get_link(res));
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
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &pointer_implementation, state, pointer_resource_destroy);
    wl_list_insert(&state->pointer_resources, wl_resource_get_link(res));

    // A client that already has pointer focus gets enter on its new pointer too.
    if (state->pointer_focus && wl_resource_get_client(state->pointer_focus) == client) {
        wl_pointer_send_enter(res, input_serial(state, res, XWM_SERIAL_POINTER_ENTER),
                              state->pointer_focus, state->pointer_x, state->pointer_y);
        if (wl_resource_get_version(res) >= WL_POINTER_FRAME_SINCE_VERSION)
            wl_pointer_send_frame(res);
    }
}

static void seat_get_keyboard(wl_client *client, wl_resource *seat_res, uint32_t id)
{
    struct xwm_state *state = (struct xwm_state *)wl_resource_get_user_data(seat_res);

    auto *res = wl_resource_create(client, &wl_keyboard_interface,
                                   std::min((uint32_t)wl_resource_get_version(seat_res), 9U), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &keyboard_implementation, state, keyboard_resource_destroy);
    wl_list_insert(&state->keyboard_resources, wl_resource_get_link(res));

    send_keymap(state, res);

    // A client that already has keyboard focus gets enter on its new keyboard too.
    if (state->keyboard_focus && wl_resource_get_client(state->keyboard_focus) == client)
        send_keyboard_enter(state, res);
}

static void seat_get_touch(wl_client *, wl_resource *, uint32_t) {}

static void seat_release(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static const struct wl_seat_interface seat_implementation = {
    .get_pointer  = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch    = seat_get_touch,
    .release      = seat_release,
};

static void seat_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct xwm_state *state = (struct xwm_state *)data;

    uint32_t v   = std::min(version, 9u);
    auto    *res = wl_resource_create(client, &wl_seat_interface, v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &seat_implementation, state, nullptr);

    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);

    if (v >= 2) wl_seat_send_name(res, "xwm-seat");

    XWM_LOG_DEBUG << "seat: bound version=" << v << std::endl;
}

void seat_global_create(struct xwm_state *state)
{
    wl_list_init(&state->cursor_surface_listener.link);
    wl_list_init(&state->keyboard_resources);
    wl_list_init(&state->pointer_resources);
    wl_list_init(&state->keyboard_focus_listener.link);
    wl_list_init(&state->pointer_focus_listener.link);
    state->default_keymap = default_keymap();
    state->keymap         = state->default_keymap;
    state->seat_global = wl_global_create(state->display, &wl_seat_interface, 9, state, seat_bind);
}

// ---------------------------------------------------------------------------
// Event dispatch helpers (called from session when input arrives)
// ---------------------------------------------------------------------------

static struct wl_resource *find_surface_by_id(struct xwm_state *state, uint32_t surface_id)
{
    xwm_surface_data *surf = compositor_surface(state, surface_id);
    return surf ? surf->self : nullptr;
}

// Call fn for every resource in `list` that belongs to `surface`'s client.
template <typename Fn>
static void for_client_resources(struct wl_list *list, struct wl_resource *surface, Fn fn)
{
    if (!surface) return;
    wl_client   *client = wl_resource_get_client(surface);
    wl_resource *res;
    wl_resource_for_each(res, list)
    {
        if (wl_resource_get_client(res) == client) fn(res);
    }
}

static void pointer_frame(wl_resource *ptr)
{
    if (wl_resource_get_version(ptr) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(ptr);
}

// ---- keyboard focus ------------------------------------------------------

static void on_keyboard_focus_destroy(struct wl_listener *listener, void *)
{
    struct xwm_state *state = wl_container_of(listener, state, keyboard_focus_listener);
    state->keyboard_focus   = nullptr; // the surface is gone: no leave to send
    wl_list_remove(&state->keyboard_focus_listener.link);
    wl_list_init(&state->keyboard_focus_listener.link);
}

bool seat_has_keyboard_focus(struct xwm_state *state, struct wl_client *client)
{
    return state->keyboard_focus && wl_resource_get_client(state->keyboard_focus) == client;
}

void seat_set_keyboard_focus(struct xwm_state *state, struct wl_resource *surface)
{
    if (surface == state->keyboard_focus) return;
    wl_client *old_client =
        state->keyboard_focus ? wl_resource_get_client(state->keyboard_focus) : nullptr;
    if (state->keyboard_focus) {
        for_client_resources(
            &state->keyboard_resources, state->keyboard_focus, [&](wl_resource *k) {
                wl_keyboard_send_leave(k, xwm_next_serial(state), state->keyboard_focus);
            });
        wl_list_remove(&state->keyboard_focus_listener.link);
        wl_list_init(&state->keyboard_focus_listener.link);
    }
    state->keyboard_focus = surface;
    if (!surface) return;
    state->keyboard_focus_listener.notify = on_keyboard_focus_destroy;
    wl_resource_add_destroy_listener(surface, &state->keyboard_focus_listener);
    // A client gaining focus is told the selections first, as the protocol
    // says (and only then: see data_device.cpp's get_data_device).
    wl_client *client = wl_resource_get_client(surface);
    if (client != old_client) {
        data_device_focus_client(state, client);
        primary_selection_focus_client(state, client);
    }
    for_client_resources(&state->keyboard_resources, surface,
                         [&](wl_resource *k) { send_keyboard_enter(state, k); });
}

// Resolve the surface an input event names.  0 means "the current focus";
// a nonzero id that no longer exists makes the event stale (returns false).
static bool resolve_target(struct xwm_state *state, uint32_t surface_id, wl_resource **out)
{
    *out = nullptr;
    if (!surface_id) return true;
    *out = find_surface_by_id(state, surface_id);
    return *out != nullptr;
}

static uint32_t now_ms()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

void seat_send_key(struct xwm_state *state, uint32_t surface_id, uint32_t time_ms, uint32_t key,
                   uint32_t key_state)
{
    // The viewer says which surface the key is for: focus follows it.  A key
    // for a surface that's gone is dropped rather than sent to whoever has
    // focus now.
    wl_resource *target;
    if (!resolve_target(state, surface_id, &target)) return;
    if (target) seat_set_keyboard_focus(state, target);

    auto &down = state->keys_down;
    auto  it   = std::find(down.begin(), down.end(), key);
    if (key_state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        if (it == down.end()) down.push_back(key);
    } else {
        if (it != down.end()) down.erase(it);
    }
    for_client_resources(&state->keyboard_resources, state->keyboard_focus, [&](wl_resource *k) {
        wl_keyboard_send_key(k, input_serial(state, k, XWM_SERIAL_KEY), time_ms, key, key_state);
    });
}

void seat_send_modifiers(struct xwm_state *state, uint32_t surface_id, uint32_t depressed,
                         uint32_t latched, uint32_t locked, uint32_t group)
{
    // The modifier state is always recorded (it's sent with the next enter);
    // like a key, an update for a surface moves focus there first.
    state->mods_depressed = depressed;
    state->mods_latched   = latched;
    state->mods_locked    = locked;
    state->mods_group     = group;
    wl_resource *target;
    if (!resolve_target(state, surface_id, &target)) return;
    if (target && target != state->keyboard_focus) {
        seat_set_keyboard_focus(state, target); // enter already carries the new modifiers
        return;
    }
    for_client_resources(&state->keyboard_resources, state->keyboard_focus, [&](wl_resource *k) {
        wl_keyboard_send_modifiers(k, xwm_next_serial(state), depressed, latched, locked, group);
    });
}

// ---- pointer focus -------------------------------------------------------

static void on_pointer_focus_destroy(struct wl_listener *listener, void *)
{
    struct xwm_state *state = wl_container_of(listener, state, pointer_focus_listener);
    state->pointer_focus    = nullptr;
    state->pointer_enters.clear();
    // A grab ends with its surface: its client can't receive the release.
    state->buttons_down.clear();
    state->held_presses.clear();
    state->grab_pending_surface = 0;
    wl_list_remove(&state->pointer_focus_listener.link);
    wl_list_init(&state->pointer_focus_listener.link);
}

static void pointer_leave_focus(struct xwm_state *state)
{
    if (!state->pointer_focus) return;
    for_client_resources(&state->pointer_resources, state->pointer_focus, [&](wl_resource *p) {
        wl_pointer_send_leave(p, xwm_next_serial(state), state->pointer_focus);
        pointer_frame(p);
    });
    wl_list_remove(&state->pointer_focus_listener.link);
    wl_list_init(&state->pointer_focus_listener.link);
    state->pointer_focus = nullptr;
    state->pointer_enters.clear();
}

// Move pointer focus to `surface` at (sx, sy): leave to the old client, enter
// to the new one.  Re-entering the focused surface is just a motion.
static void pointer_focus_to(struct xwm_state *state, wl_resource *surface, wl_fixed_t sx,
                             wl_fixed_t sy, uint32_t time_ms)
{
    state->pointer_x = sx;
    state->pointer_y = sy;
    if (surface == state->pointer_focus) {
        for_client_resources(&state->pointer_resources, surface, [&](wl_resource *p) {
            wl_pointer_send_motion(p, time_ms, sx, sy);
            pointer_frame(p);
        });
        return;
    }
    pointer_leave_focus(state); // also forgets the old enter serials
    state->pointer_focus                 = surface;
    state->pointer_focus_listener.notify = on_pointer_focus_destroy;
    wl_resource_add_destroy_listener(surface, &state->pointer_focus_listener);
    for_client_resources(&state->pointer_resources, surface, [&](wl_resource *p) {
        wl_pointer_send_enter(p, input_serial(state, p, XWM_SERIAL_POINTER_ENTER), surface, sx, sy);
        pointer_frame(p);
    });
}

// Pointer events name the surface they're for.  While buttons are held the
// pointer is grabbed by the focused surface: everything goes there (a release
// must reach the client that got the press) and focus changes wait.
// Otherwise an event for another surface moves focus there first, so pointer
// focus follows whichever viewer is sending.  Returns false if there's
// nowhere to deliver the event.
static bool pointer_target(struct xwm_state *state, uint32_t surface_id, bool have_pos,
                           wl_fixed_t sx, wl_fixed_t sy, uint32_t time_ms)
{
    wl_resource *target;
    if (!resolve_target(state, surface_id, &target)) return false;
    if (!state->buttons_down.empty()) {
        if (target && target != state->pointer_focus) {
            state->grab_pending_surface = surface_id;
            state->grab_pending_x       = sx;
            state->grab_pending_y       = sy;
            return false; // coordinates are for another surface: don't forward
        }
        state->grab_pending_surface = 0;
        return state->pointer_focus != nullptr;
    }
    if (target && target != state->pointer_focus)
        pointer_focus_to(state, target, have_pos ? sx : state->pointer_x,
                         have_pos ? sy : state->pointer_y, time_ms);
    return state->pointer_focus != nullptr;
}

void seat_send_pointer_enter(struct xwm_state *state, uint32_t surface_id, wl_fixed_t sx,
                             wl_fixed_t sy)
{
    struct wl_resource *surface = find_surface_by_id(state, surface_id);
    if (!surface) return;
    if (!state->buttons_down.empty() && surface != state->pointer_focus) {
        // Grabbed: enter the new surface once the buttons are released.
        state->grab_pending_surface = surface_id;
        state->grab_pending_x       = sx;
        state->grab_pending_y       = sy;
        return;
    }
    pointer_focus_to(state, surface, sx, sy, now_ms());
}

void seat_send_pointer_leave(struct xwm_state *state, uint32_t surface_id)
{
    struct wl_resource *surface = find_surface_by_id(state, surface_id);
    if (!surface || surface != state->pointer_focus) return;
    if (!state->buttons_down.empty()) return; // grabbed: stays focused until release
    pointer_leave_focus(state);
}

void seat_send_pointer_axis(struct xwm_state *state, uint32_t surface_id, uint32_t time_ms,
                            uint32_t axis, wl_fixed_t value)
{
    if (!pointer_target(state, surface_id, false, 0, 0, time_ms)) return;
    for_client_resources(&state->pointer_resources, state->pointer_focus, [&](wl_resource *p) {
        wl_pointer_send_axis(p, time_ms, axis, value);
        pointer_frame(p);
    });
}

void seat_send_pointer_scroll(struct xwm_state *state, uint32_t surface_id, uint32_t time_ms,
                              const xwm_ptr_scroll &s)
{
    const uint32_t f = s.flags;
    if (!pointer_target(state, surface_id, false, 0, 0, time_ms)) return;
    for_client_resources(&state->pointer_resources, state->pointer_focus, [&](wl_resource *p) {
        const int ver = wl_resource_get_version(p);
        if ((f & XWM_SCROLL_HAS_SOURCE) && ver >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION &&
            (s.source <= WL_POINTER_AXIS_SOURCE_CONTINUOUS ||
             (s.source == WL_POINTER_AXIS_SOURCE_WHEEL_TILT &&
              ver >= WL_POINTER_AXIS_SOURCE_WHEEL_TILT_SINCE_VERSION)))
            wl_pointer_send_axis_source(p, s.source);
        for (uint32_t axis = 0; axis < 2; ++axis) {
            if ((f & (XWM_SCROLL_DIRECTION << axis)) &&
                ver >= WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION &&
                s.direction[axis] <= WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED)
                wl_pointer_send_axis_relative_direction(p, axis, s.direction[axis]);
            if ((f & (XWM_SCROLL_VALUE120 << axis)) && s.value120[axis] != 0) {
                if (ver >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION)
                    wl_pointer_send_axis_value120(p, axis, s.value120[axis]);
                else if (ver >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION &&
                         s.value120[axis] / 120 != 0)
                    wl_pointer_send_axis_discrete(p, axis, s.value120[axis] / 120);
            }
            if (f & (XWM_SCROLL_VALUE << axis))
                wl_pointer_send_axis(p, time_ms, axis, (wl_fixed_t)s.value[axis]);
            if ((f & (XWM_SCROLL_STOP << axis)) && ver >= WL_POINTER_AXIS_STOP_SINCE_VERSION)
                wl_pointer_send_axis_stop(p, time_ms, axis);
        }
        pointer_frame(p);
    });
}

void seat_send_pointer_motion(struct xwm_state *state, uint32_t surface_id, uint32_t time_ms,
                              wl_fixed_t sx, wl_fixed_t sy)
{
    wl_resource *before = state->pointer_focus;
    if (!pointer_target(state, surface_id, true, sx, sy, time_ms)) return;
    if (state->pointer_focus != before) return; // the enter carried this position
    state->pointer_x = sx;
    state->pointer_y = sy;
    for_client_resources(&state->pointer_resources, state->pointer_focus, [&](wl_resource *p) {
        wl_pointer_send_motion(p, time_ms, sx, sy);
        pointer_frame(p);
    });
}

void seat_send_pointer_button(struct xwm_state *state, uint32_t surface_id, uint32_t time_ms,
                              uint32_t button, uint32_t button_state)
{
    auto &down    = state->buttons_down;
    auto  it      = std::find(down.begin(), down.end(), button);
    bool  pressed = button_state == WL_POINTER_BUTTON_STATE_PRESSED;
    // A release is for the client holding the grab whatever surface it names.
    if (pressed || it == down.end()) {
        if (!pointer_target(state, surface_id, false, 0, 0, time_ms)) return;
    }
    if (!state->pointer_focus) return;
    const bool new_press = pressed && it == down.end();
    if (new_press) down.push_back(button);
    if (!pressed && it != down.end()) down.erase(it);
    sync_held_presses(state);
    for_client_resources(&state->pointer_resources, state->pointer_focus, [&](wl_resource *p) {
        uint32_t serial =
            pressed ? input_serial(state, p, XWM_SERIAL_BUTTON_PRESS) : xwm_next_serial(state);
        if (new_press) state->held_presses.push_back({button, serial, wl_resource_get_client(p)});
        wl_pointer_send_button(p, serial, time_ms, button, button_state);
        pointer_frame(p);
    });
    // Grab over: an enter that arrived during it applies now.
    if (down.empty() && state->grab_pending_surface) {
        uint32_t id                 = state->grab_pending_surface;
        state->grab_pending_surface = 0;
        if (wl_resource *s = find_surface_by_id(state, id))
            pointer_focus_to(state, s, state->grab_pending_x, state->grab_pending_y, time_ms);
    }
}

void seat_surface_unmapped(xwm_state *state, wl_resource *surface, uint32_t id)
{
    if (state->keyboard_focus == surface) {
        state->keys_down.clear();
        seat_set_keyboard_focus(state, nullptr);
    }
    if (state->grab_pending_surface == id) state->grab_pending_surface = 0;
    if (state->pointer_focus != surface) return;
    state->grab_pending_surface = 0;
    while (!state->buttons_down.empty())
        seat_send_pointer_button(state, 0, now_ms(), state->buttons_down.back(),
                                 WL_POINTER_BUTTON_STATE_RELEASED);
    pointer_leave_focus(state);
}

void seat_release_all(struct xwm_state *state)
{
    const uint32_t t = now_ms();
    // Keys and buttons held via the old primary viewer won't see a release.
    std::vector<uint32_t> keys = state->keys_down;
    for (uint32_t k : keys) seat_send_key(state, 0, t, k, WL_KEYBOARD_KEY_STATE_RELEASED);
    state->keys_down.clear();
    std::vector<uint32_t> buttons = state->buttons_down;
    for (uint32_t b : buttons)
        seat_send_pointer_button(state, 0, t, b, WL_POINTER_BUTTON_STATE_RELEASED);
    state->buttons_down.clear();
    state->held_presses.clear();
    state->grab_pending_surface = 0;
    if (state->mods_depressed || state->mods_latched)
        seat_send_modifiers(state, 0, 0, 0, state->mods_locked, state->mods_group);
    // The new primary's pointer is somewhere else: its next event re-enters.
    pointer_leave_focus(state);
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
    XWM_LOG_INFO << "seat: keymap updated (" << state->keymap.size() << " bytes, repeat "
                 << repeat_rate << "/s after " << repeat_delay << "ms)\n";
}
