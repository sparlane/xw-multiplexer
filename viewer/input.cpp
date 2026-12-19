#include "input.hpp"
#include "display_impl.hpp"
#include "connection.hpp"
#include "../common/wire.hpp"
#include "../cursor-shape-v1-client.h"

#include <wayland-client.h>
#include <linux/input-event-codes.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/mman.h>
#include <vector>
#include <algorithm>
#include <string>

// ---------------------------------------------------------------------------
// Input capture state
// ---------------------------------------------------------------------------
struct PointerState; // forward declaration — defined below

struct InputState {
    ViewerDisplayImpl    *impl               = nullptr;
    ViewerConnection     *conn               = nullptr;
    struct wl_seat       *seat               = nullptr;
    struct wl_keyboard   *keyboard           = nullptr;
    struct wl_pointer    *pointer            = nullptr;
    uint32_t              focused_surface_id = 0;
    PointerState         *ps                 = nullptr; // owned; freed by input_cleanup()
    std::string           keymap;                       // real keyboard's XKB_V1 keymap
    std::vector<uint32_t> keys_down;                    // keys pressed in our windows
    int32_t               repeat_rate  = 25;
    int32_t               repeat_delay = 600;
};

// ---------------------------------------------------------------------------
// wl_data_device listener — monitors real compositor's clipboard
// ---------------------------------------------------------------------------

// Tracks per-offer MIME types while we accumulate them
struct OfferCtx {
    ViewerDisplayImpl       *impl;
    struct wl_data_offer    *offer;
    std::vector<std::string> mimes;
};

static void dd_data_offer(void *data, struct wl_data_device *, struct wl_data_offer *offer)
{
    auto *impl = (ViewerDisplayImpl *)data;

    // Allocate context for this offer; will be attached as user data once we get
    // the MIME types via the offer_offer events (fired right after this callback).
    auto *ctx = new OfferCtx{impl, offer, {}};

    static const struct wl_data_offer_listener offer_listener = {
        .offer          = [](void       *ud, struct wl_data_offer *,
                    const char *mime) { ((OfferCtx *)ud)->mimes.emplace_back(mime); },
        .source_actions = [](void *, struct wl_data_offer *, uint32_t) {},
        .action         = [](void *, struct wl_data_offer *, uint32_t) {},
    };
    wl_data_offer_add_listener(offer, &offer_listener, ctx);
}

static void dd_enter(void *, struct wl_data_device *, uint32_t, struct wl_surface *, wl_fixed_t,
                     wl_fixed_t, struct wl_data_offer *)
{
}
static void dd_leave(void *, struct wl_data_device *) {}
static void dd_motion(void *, struct wl_data_device *, uint32_t, wl_fixed_t, wl_fixed_t) {}
static void dd_drop(void *, struct wl_data_device *) {}

static void dd_selection(void *data, struct wl_data_device *, struct wl_data_offer *offer)
{
    auto *impl = (ViewerDisplayImpl *)data;

    cancel_fetches(impl, XWM_MSG_SEL_FETCHED);
    // Destroy old incoming offer
    if (impl->incoming_offer) {
        // Retrieve context (stored as user data by the offer_listener above)
        // and free it before destroying the offer.
        void *ud = wl_data_offer_get_user_data(impl->incoming_offer);
        delete (OfferCtx *)ud;
        wl_data_offer_destroy(impl->incoming_offer);
        impl->incoming_offer = nullptr;
        impl->incoming_offer_mimes.clear();
    }

    if (!offer) {
        // Selection cleared
        impl->incoming_offer_mimes.clear();
        if (impl->conn) {
            xwm_sel_offer_hdr hdr{0};
            xwm_send(impl->conn->fd(), XWM_MSG_SEL_INCOMING, &hdr, sizeof(hdr));
        }
        return;
    }

    // Retrieve the OfferCtx that was populated by dd_data_offer
    auto *ctx = (OfferCtx *)wl_data_offer_get_user_data(offer);
    if (!ctx) return;

    impl->incoming_offer       = offer;
    impl->incoming_offer_mimes = ctx->mimes;

    // Forward the MIME list to the server
    if (impl->conn) {
        uint32_t             count = (uint32_t)ctx->mimes.size();
        std::vector<uint8_t> payload(sizeof(xwm_sel_offer_hdr));
        memcpy(payload.data(), &count, sizeof(count));
        for (auto &m : ctx->mimes) {
            payload.insert(payload.end(), (const uint8_t *)m.data(),
                           (const uint8_t *)m.data() + m.size());
            payload.push_back(0);
        }
        xwm_send(impl->conn->fd(), XWM_MSG_SEL_INCOMING, payload.data(), (uint32_t)payload.size());
    }

    // Keep ctx alive (we'll free it when the offer is replaced/destroyed)
    // ctx is already stored as user data on the offer via the offer_listener
}

// ---------------------------------------------------------------------------
// Keyboard listener
// ---------------------------------------------------------------------------
// Forward the real keyboard's keymap and repeat settings: the keycodes and
// modifier masks we forward only mean the right thing to apps under it.
static void send_keymap(InputState *in)
{
    if (in->keymap.empty() || !in->conn) return;
    xwm_viewer_keymap hdr{};
    hdr.format       = WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1;
    hdr.repeat_rate  = in->repeat_rate;
    hdr.repeat_delay = in->repeat_delay;
    hdr.keymap_size  = (uint32_t)in->keymap.size() + 1;
    std::vector<uint8_t> payload(sizeof(hdr) + hdr.keymap_size);
    memcpy(payload.data(), &hdr, sizeof(hdr));
    memcpy(payload.data() + sizeof(hdr), in->keymap.c_str(), hdr.keymap_size);
    xwm_send(in->conn->fd(), XWM_MSG_VIEWER_KEYMAP, payload.data(), (uint32_t)payload.size());
}

static void kbd_keymap(void *data, struct wl_keyboard *, uint32_t format, int32_t fd, uint32_t size)
{
    auto *in = (InputState *)data;
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP) {
        // No keymap any more: tell the server to stop using our last one.
        in->keymap.clear();
        if (in->conn) {
            xwm_viewer_keymap hdr{};
            hdr.format       = WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP;
            hdr.repeat_rate  = in->repeat_rate;
            hdr.repeat_delay = in->repeat_delay;
            xwm_send(in->conn->fd(), XWM_MSG_VIEWER_KEYMAP, &hdr, sizeof(hdr));
        }
        close(fd);
        return;
    }
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0 && size <= 1024 * 1024) {
        void *map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map != MAP_FAILED) {
            in->keymap.assign((const char *)map, strnlen((const char *)map, size));
            munmap(map, size);
            send_keymap(in);
        }
    }
    close(fd);
}

static void kbd_enter(void *data, struct wl_keyboard *, uint32_t serial, struct wl_surface *surf,
                      struct wl_array *)
{
    auto *in                  = (InputState *)data;
    in->impl->keyboard_serial = serial;
    auto &map                 = in->impl->wl_to_xwm_id;
    auto  it                  = map.find(surf);
    in->focused_surface_id    = (it != map.end()) ? it->second : 0;
}

static void kbd_leave(void *data, struct wl_keyboard *, uint32_t, struct wl_surface *)
{
    auto *in = (InputState *)data;
    // After leave the real compositor treats every key as released, and we'll
    // never see their releases: forward them (and lifted modifiers) so the
    // app doesn't keep a key held, or auto-repeat it.
    if (in->conn) {
        for (uint32_t key : in->keys_down) {
            xwm_input_key msg{};
            msg.surface_id = in->focused_surface_id;
            msg.key        = key;
            msg.state      = WL_KEYBOARD_KEY_STATE_RELEASED;
            xwm_send(in->conn->fd(), XWM_MSG_INPUT_KEY, &msg, sizeof(msg));
        }
        xwm_input_key mods{};
        mods.surface_id = in->focused_surface_id;
        mods.key        = XWM_KEY_MODIFIERS_ONLY;
        xwm_send(in->conn->fd(), XWM_MSG_INPUT_KEY, &mods, sizeof(mods));
    }
    in->keys_down.clear();
    in->focused_surface_id = 0;
}

static void kbd_key(void *data, struct wl_keyboard *, uint32_t serial, uint32_t time, uint32_t key,
                    uint32_t state)
{
    auto *in = (InputState *)data;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) in->impl->last_input_serial = serial;
    auto it = std::find(in->keys_down.begin(), in->keys_down.end(), key);
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED && it == in->keys_down.end())
        in->keys_down.push_back(key);
    else if (state == WL_KEYBOARD_KEY_STATE_RELEASED && it != in->keys_down.end())
        in->keys_down.erase(it);
    xwm_input_key msg{};
    msg.surface_id = in->focused_surface_id;
    msg.time_ms    = time;
    msg.key        = key;
    msg.state      = state;
    xwm_send(in->conn->fd(), XWM_MSG_INPUT_KEY, &msg, sizeof(msg));
}

static void kbd_modifiers(void *data, struct wl_keyboard *, uint32_t, uint32_t depressed,
                          uint32_t latched, uint32_t locked, uint32_t group)
{
    auto *in = (InputState *)data;
    // Report modifiers separately so an already-held Shift applies to the first key.
    xwm_input_key msg{};
    msg.surface_id     = in->focused_surface_id;
    msg.key            = XWM_KEY_MODIFIERS_ONLY;
    msg.mods_depressed = depressed;
    msg.mods_latched   = latched;
    msg.mods_locked    = locked;
    msg.group          = group;
    xwm_send(in->conn->fd(), XWM_MSG_INPUT_KEY, &msg, sizeof(msg));
}

static void kbd_repeat_info(void *data, struct wl_keyboard *, int32_t rate, int32_t delay)
{
    auto *in         = (InputState *)data;
    in->repeat_rate  = rate;
    in->repeat_delay = delay;
    send_keymap(in);
}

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
    uint32_t    focused_surface_id = 0;
    // Axis events of the current wl_pointer.frame (flags == 0: none)
    xwm_ptr_scroll scroll{};
    uint32_t       scroll_time = 0;
};

static void ptr_enter(void *data, struct wl_pointer *, uint32_t serial, struct wl_surface *surf,
                      wl_fixed_t x, wl_fixed_t y)
{
    auto *ps                     = (PointerState *)data;
    ps->in->impl->pointer_serial = serial;

    auto &map = ps->in->impl->wl_to_xwm_id;
    auto  it  = map.find(surf);
    if (it == map.end()) return;
    ps->focused_surface_id = it->second;

    xwm_input_ptr msg{};
    msg.surface_id = ps->focused_surface_id;
    msg.event_type = XWM_PTR_ENTER;
    msg.x          = x;
    msg.y          = y;
    xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, &msg, sizeof(msg));
}

static void ptr_leave(void *data, struct wl_pointer *, uint32_t, struct wl_surface *)
{
    auto         *ps = (PointerState *)data;
    xwm_input_ptr msg{};
    msg.surface_id = ps->focused_surface_id;
    msg.event_type = XWM_PTR_LEAVE;
    xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, &msg, sizeof(msg));
    ps->focused_surface_id = 0;
}

static void ptr_motion(void *data, struct wl_pointer *, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    auto         *ps = (PointerState *)data;
    xwm_input_ptr msg{};
    msg.surface_id = ps->focused_surface_id;
    msg.event_type = XWM_PTR_MOTION;
    msg.time_ms    = time;
    msg.x          = x;
    msg.y          = y;
    xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, &msg, sizeof(msg));
}

static void ptr_button(void *data, struct wl_pointer *, uint32_t serial, uint32_t time,
                       uint32_t button, uint32_t state)
{
    auto *ps = (PointerState *)data;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        ps->in->impl->last_button_serial = serial;
        ps->in->impl->last_input_serial  = serial;
    }
    xwm_input_ptr msg{};
    msg.surface_id   = ps->focused_surface_id;
    msg.event_type   = XWM_PTR_BUTTON;
    msg.time_ms      = time;
    msg.button       = button;
    msg.button_state = state;
    xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, &msg, sizeof(msg));
}

// A single axis event (XWM_PTR_AXIS), for a server older than protocol 11
// or a real pointer without frames.
static void send_axis(PointerState *ps, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    xwm_input_ptr msg{};
    msg.surface_id = ps->focused_surface_id;
    msg.event_type = XWM_PTR_AXIS;
    msg.time_ms    = time;
    msg.button     = axis;
    msg.x          = value;
    xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, &msg, sizeof(msg));
}

// Scroll events are gathered until wl_pointer.frame and sent as one
// XWM_PTR_SCROLL, so the app gets the same frame (source, value120, stop...).
static void ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
                     wl_fixed_t value)
{
    auto *ps = (PointerState *)data;
    if (axis > 1) return;
    if (wl_pointer_get_version(p) < WL_POINTER_FRAME_SINCE_VERSION) {
        send_axis(ps, time, axis, value);
        return;
    }
    ps->scroll.flags |= XWM_SCROLL_VALUE << axis;
    ps->scroll.value[axis] += value;
    ps->scroll_time = time;
}

static void ptr_frame(void *data, struct wl_pointer *)
{
    auto *ps = (PointerState *)data;
    if (!ps->scroll.flags) return;
    const xwm_ptr_scroll &s = ps->scroll;
    if (ps->in->impl->protocol_version >= 11) {
        uint8_t       buf[sizeof(xwm_input_ptr) + sizeof(xwm_ptr_scroll)];
        xwm_input_ptr msg{};
        msg.surface_id = ps->focused_surface_id;
        msg.event_type = XWM_PTR_SCROLL;
        msg.time_ms    = ps->scroll_time;
        memcpy(buf, &msg, sizeof(msg));
        memcpy(buf + sizeof(msg), &s, sizeof(s));
        xwm_send(ps->in->conn->fd(), XWM_MSG_INPUT_PTR, buf, sizeof(buf));
    } else {
        for (uint32_t axis = 0; axis < 2; ++axis)
            if (s.flags & (XWM_SCROLL_VALUE << axis))
                send_axis(ps, ps->scroll_time, axis, s.value[axis]);
    }
    ps->scroll = {};
}

static void ptr_axis_source(void *data, struct wl_pointer *, uint32_t source)
{
    auto *ps = (PointerState *)data;
    ps->scroll.flags |= XWM_SCROLL_HAS_SOURCE;
    ps->scroll.source = source;
}

static void ptr_axis_stop(void *data, struct wl_pointer *, uint32_t time, uint32_t axis)
{
    auto *ps = (PointerState *)data;
    if (axis > 1) return;
    ps->scroll.flags |= XWM_SCROLL_STOP << axis;
    ps->scroll_time = time;
}

static void add_value120(PointerState *ps, uint32_t axis, int32_t v120)
{
    if (axis > 1) return;
    ps->scroll.flags |= XWM_SCROLL_VALUE120 << axis;
    ps->scroll.value120[axis] += v120;
}

// Before wl_pointer v8, whole wheel clicks.
static void ptr_axis_discrete(void *data, struct wl_pointer *, uint32_t axis, int32_t discrete)
{
    add_value120((PointerState *)data, axis, discrete * 120);
}

static void ptr_axis_value120(void *data, struct wl_pointer *, uint32_t axis, int32_t v120)
{
    add_value120((PointerState *)data, axis, v120);
}

static void ptr_axis_relative_direction(void *data, struct wl_pointer *, uint32_t axis,
                                        uint32_t direction)
{
    auto *ps = (PointerState *)data;
    if (axis > 1) return;
    ps->scroll.flags |= XWM_SCROLL_DIRECTION << axis;
    ps->scroll.direction[axis] = direction;
}

static const struct wl_pointer_listener ptr_listener = {
    .enter                   = ptr_enter,
    .leave                   = ptr_leave,
    .motion                  = ptr_motion,
    .button                  = ptr_button,
    .axis                    = ptr_axis,
    .frame                   = ptr_frame,
    .axis_source             = ptr_axis_source,
    .axis_stop               = ptr_axis_stop,
    .axis_discrete           = ptr_axis_discrete,
    .axis_value120           = ptr_axis_value120,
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
        auto *ps          = new PointerState{in, 0};
        in->ps            = ps;
        in->pointer       = wl_seat_get_pointer(seat);
        in->impl->pointer = in->pointer;
        in->impl->seat    = seat;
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
    auto *in = new InputState();
    in->impl = impl;
    in->conn = conn;

    // We need a wl_seat — bind it via a fresh registry listener
    struct wl_registry *reg = wl_display_get_registry(impl->display);

    struct Ctx {
        InputState     *in;
        struct wl_seat *seat;
    };
    auto *ctx = new Ctx{in, nullptr};

    static const struct wl_registry_listener input_registry_listener = {
        .global =
            [](void *data, struct wl_registry *r, uint32_t name, const char *iface,
               uint32_t version) {
                auto *c = (Ctx *)data;
                if (strcmp(iface, wl_seat_interface.name) == 0) {
                    c->seat     = (wl_seat *)wl_registry_bind(r, name, &wl_seat_interface,
                                                          version < 9 ? version : 9);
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
    impl->input_state = in;

    // Set up data device for clipboard monitoring if the manager is available.
    if (impl->data_device_manager && in->seat && !impl->data_device) {
        impl->data_device =
            wl_data_device_manager_get_data_device(impl->data_device_manager, in->seat);
        if (impl->data_device) {
            static const struct wl_data_device_listener dd_listener = {
                .data_offer = dd_data_offer,
                .enter      = dd_enter,
                .leave      = dd_leave,
                .motion     = dd_motion,
                .drop       = dd_drop,
                .selection  = dd_selection,
            };
            wl_data_device_add_listener(impl->data_device, &dd_listener, impl);
            wl_display_roundtrip(impl->display);
        }
    }
    primary_selection_init(impl, in->seat);

    return true;
}

void input_cleanup(ViewerDisplayImpl *impl)
{
    auto *in = impl->input_state;
    if (!in) return;

    if (in->keyboard) {
        wl_keyboard_destroy(in->keyboard);
        in->keyboard = nullptr;
    }
    if (impl->cursor_shape_dev) {
        wp_cursor_shape_device_v1_destroy(impl->cursor_shape_dev);
        impl->cursor_shape_dev = nullptr;
    }
    if (in->pointer) {
        wl_pointer_destroy(in->pointer);
        in->pointer = nullptr;
    }
    if (in->seat) {
        wl_seat_destroy(in->seat);
        in->seat = nullptr;
    }
    delete in->ps;
    delete in;
    impl->input_state = nullptr;
    // Note: impl->data_device and impl->data_device_manager are owned by
    // ViewerDisplay::~ViewerDisplay() and released there.
}
