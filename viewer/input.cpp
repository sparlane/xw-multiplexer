#include "input.hpp"
#include "display_impl.hpp"
#include "picker.hpp"
#include "connection.hpp"
#include "../common/wire.hpp"

#include <wayland-client.h>
#include <linux/input-event-codes.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Input capture state
// ---------------------------------------------------------------------------
struct InputState {
    ViewerDisplayImpl *impl;
    ViewerConnection  *conn;
    struct wl_seat    *seat;
    struct wl_keyboard *keyboard;
    struct wl_pointer  *pointer;
    uint32_t focused_surface_id;  // id of the surface currently in focus
};

// ---------------------------------------------------------------------------
// Keyboard listener
// ---------------------------------------------------------------------------
static void kbd_keymap(void *, struct wl_keyboard *, uint32_t, int32_t fd, uint32_t)
{
    close(fd); // we don't use the real keymap — the server has its own
}

static void kbd_enter(void *data, struct wl_keyboard *, uint32_t,
                       struct wl_surface *surf, struct wl_array *)
{
    auto *in = (InputState *)data;
    // Use the surface pointer cast to uint32 as surface_id (same as server)
    in->focused_surface_id = (uint32_t)(uintptr_t)surf;
}

static void kbd_leave(void *data, struct wl_keyboard *, uint32_t, struct wl_surface *)
{
    auto *in = (InputState *)data;
    in->focused_surface_id = 0;
}

static void kbd_key(void *data, struct wl_keyboard *, uint32_t,
                     uint32_t time, uint32_t key, uint32_t state)
{
    auto *in = (InputState *)data;
    xwm_input_key msg{};
    msg.surface_id = in->focused_surface_id;
    msg.time_ms    = time;
    msg.key        = key;
    msg.state      = state;
    xwm_send(in->conn->fd(), XWM_MSG_INPUT_KEY, &msg, sizeof(msg));
}

static void kbd_modifiers(void *data, struct wl_keyboard *, uint32_t,
                           uint32_t depressed, uint32_t latched,
                           uint32_t locked, uint32_t group)
{
    auto *in = (InputState *)data;
    // Piggyback modifier state by sending a key event with key=0
    // A real implementation would batch this; for now it works
    xwm_input_key msg{};
    msg.surface_id    = in->focused_surface_id;
    msg.key           = UINT32_MAX; // sentinel: modifiers-only update
    msg.mods_depressed = depressed;
    msg.mods_latched  = latched;
    msg.mods_locked   = locked;
    msg.group         = group;
    xwm_send(in->conn->fd(), XWM_MSG_INPUT_KEY, &msg, sizeof(msg));
}

static void kbd_repeat_info(void *, struct wl_keyboard *, int32_t, int32_t) {}

static const struct wl_keyboard_listener kbd_listener = {
    .keymap      = kbd_keymap,
    .enter       = kbd_enter,
    .leave       = kbd_leave,
    .key         = kbd_key,
    .modifiers   = kbd_modifiers,
    .repeat_info = kbd_repeat_info,
};

// ---------------------------------------------------------------------------
// Pointer listener
// ---------------------------------------------------------------------------
struct PointerState {
    InputState *in;
    uint32_t   focused_surface_id = 0;
    bool       in_picker          = false;
    int32_t    picker_x           = 0;
    int32_t    picker_y           = 0;
};

static void ptr_enter(void *data, struct wl_pointer *, uint32_t serial,
                       struct wl_surface *surf, wl_fixed_t x, wl_fixed_t y)
{
    auto *ps = (PointerState *)data;
    ps->in_picker = false;
    ps->in->impl->pointer_serial = serial;

    // Picker window gets its own handling — don't forward to server
    if (ps->in->impl->picker_wl_surf && surf == ps->in->impl->picker_wl_surf) {
        ps->in_picker = true;
        ps->picker_x  = wl_fixed_to_int(x);
        ps->picker_y  = wl_fixed_to_int(y);
        return;
    }

    auto &map = ps->in->impl->wl_to_xwm_id;
    auto it = map.find(surf);
    if (it == map.end()) return;
    ps->focused_surface_id = it->second;

    xwm_input_ptr msg{};
    msg.surface_id = ps->focused_surface_id;
    msg.event_type = XWM_PTR_ENTER;
    msg.x = x; msg.y = y;
    xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, &msg, sizeof(msg));
}

static void ptr_leave(void *data, struct wl_pointer *, uint32_t, struct wl_surface *)
{
    auto *ps = (PointerState *)data;
    if (ps->in_picker) { ps->in_picker = false; return; }
    xwm_input_ptr msg{};
    msg.surface_id = ps->focused_surface_id;
    msg.event_type = XWM_PTR_LEAVE;
    xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, &msg, sizeof(msg));
    ps->focused_surface_id = 0;
}

static void ptr_motion(void *data, struct wl_pointer *, uint32_t time,
                        wl_fixed_t x, wl_fixed_t y)
{
    auto *ps = (PointerState *)data;
    if (ps->in_picker) {
        ps->picker_x = wl_fixed_to_int(x);
        ps->picker_y = wl_fixed_to_int(y);
        return;
    }
    xwm_input_ptr msg{};
    msg.surface_id = ps->focused_surface_id;
    msg.event_type = XWM_PTR_MOTION;
    msg.time_ms = time; msg.x = x; msg.y = y;
    xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, &msg, sizeof(msg));
}

static void ptr_button(void *data, struct wl_pointer *, uint32_t serial,
                        uint32_t time, uint32_t button, uint32_t state)
{
    auto *ps = (PointerState *)data;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED)
        ps->in->impl->last_button_serial = serial;
    if (ps->in_picker) {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED && button == BTN_LEFT)
            picker_handle_click(ps->in->impl->picker, ps->picker_x, ps->picker_y);
        return;
    }
    xwm_input_ptr msg{};
    msg.surface_id  = ps->focused_surface_id;
    msg.event_type  = XWM_PTR_BUTTON;
    msg.time_ms     = time;
    msg.button      = button;
    msg.button_state = state;
    xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, &msg, sizeof(msg));
}

static void ptr_axis(void *data, struct wl_pointer *, uint32_t time,
                      uint32_t axis, wl_fixed_t value)
{
    auto *ps = (PointerState *)data;
    xwm_input_ptr msg{};
    msg.surface_id  = ps->focused_surface_id;
    msg.event_type  = XWM_PTR_AXIS;
    msg.time_ms     = time;
    msg.button      = axis;   // repurpose: 0=vertical, 1=horizontal
    msg.x           = value;  // wl_fixed_t scroll amount
    xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, &msg, sizeof(msg));
}

static void ptr_frame(void *, struct wl_pointer *) {}
static void ptr_axis_source(void *, struct wl_pointer *, uint32_t) {}
static void ptr_axis_stop(void *, struct wl_pointer *, uint32_t, uint32_t) {}
static void ptr_axis_discrete(void *, struct wl_pointer *, uint32_t, int32_t) {}
static void ptr_axis_value120(void *, struct wl_pointer *, uint32_t, int32_t) {}
static void ptr_axis_relative_direction(void *, struct wl_pointer *, uint32_t, uint32_t) {}

static const struct wl_pointer_listener ptr_listener = {
    .enter                  = ptr_enter,
    .leave                  = ptr_leave,
    .motion                 = ptr_motion,
    .button                 = ptr_button,
    .axis                   = ptr_axis,
    .frame                  = ptr_frame,
    .axis_source            = ptr_axis_source,
    .axis_stop              = ptr_axis_stop,
    .axis_discrete          = ptr_axis_discrete,
    .axis_value120          = ptr_axis_value120,
    .axis_relative_direction = ptr_axis_relative_direction,
};

// ---------------------------------------------------------------------------
// wl_seat listener
// ---------------------------------------------------------------------------
static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    auto *in = (InputState *)data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !in->keyboard) {
        in->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(in->keyboard, &kbd_listener, in);
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !in->pointer) {
        // Use a separate PointerState so the pointer listener has its own focus
        auto *ps = new PointerState{ in, 0 };
        in->pointer = wl_seat_get_pointer(seat);
        in->impl->pointer = in->pointer;
        in->impl->seat = seat;
        wl_pointer_add_listener(in->pointer, &ptr_listener, ps);
    }
}
static void seat_name(void *, struct wl_seat *, const char *) {}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name         = seat_name,
};

// ---------------------------------------------------------------------------
// Registry handler (adds to existing registry in display)
// ---------------------------------------------------------------------------
// We can't easily hook into the existing registry, so input_init takes
// a second roundtrip on the same display to find wl_seat.

bool input_init(ViewerDisplayImpl *impl, ViewerConnection *conn)
{
    // impl->display must already be connected and roundtripped
    auto *in = new InputState{};
    in->impl = impl;
    in->conn = conn;

    // We need a wl_seat — bind it via a fresh registry listener
    struct wl_registry *reg = wl_display_get_registry(impl->display);

    struct Ctx { InputState *in; struct wl_seat *seat; };
    auto *ctx = new Ctx{ in, nullptr };

    static const struct wl_registry_listener input_registry_listener = {
        .global = [](void *data, struct wl_registry *r,
                      uint32_t name, const char *iface, uint32_t version) {
            auto *c = (Ctx *)data;
            if (strcmp(iface, wl_seat_interface.name) == 0) {
                c->seat = (wl_seat *)wl_registry_bind(
                    r, name, &wl_seat_interface, version < 9 ? version : 9);
                c->in->seat = c->seat;
                wl_seat_add_listener(c->seat, &seat_listener, c->in);
            }
        },
        .global_remove = [](void *, struct wl_registry *, uint32_t) {},
    };

    wl_registry_add_listener(reg, &input_registry_listener, ctx);
    wl_display_roundtrip(impl->display);
    wl_display_roundtrip(impl->display);
    wl_registry_destroy(reg);

    if (!in->seat) {
        fprintf(stderr, "xw-view: no wl_seat on real compositor (input unavailable)\n");
        delete in;
        delete ctx;
        return false;
    }

    delete ctx;
    return true;
}
