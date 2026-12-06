#include "cursor_shape.hpp"
#include "seat.hpp"
#include "state.hpp"
#include "../common/wire.hpp"
#include "cursor-shape-v1-server.h"

// One wp_cursor_shape_device_v1.  `pointer` is the wl_pointer it was made
// for; nullptr (a tablet tool, or the wl_pointer is gone) makes it inert.
struct shape_device {
    struct xwm_state   *state   = nullptr;
    struct wl_resource *pointer = nullptr;
    struct wl_listener  pointer_destroy;
};

static void device_pointer_destroyed(struct wl_listener *l, void *)
{
    shape_device *dev = wl_container_of(l, dev, pointer_destroy);
    wl_list_remove(&dev->pointer_destroy.link);
    wl_list_init(&dev->pointer_destroy.link);
    dev->pointer = nullptr;
}

static void device_destroy_resource(struct wl_resource *res)
{
    auto *dev = (shape_device *)wl_resource_get_user_data(res);
    wl_list_remove(&dev->pointer_destroy.link);
    delete dev;
}

static void device_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void device_set_shape(wl_client *, wl_resource *res, uint32_t serial, uint32_t shape)
{
    auto *dev = (shape_device *)wl_resource_get_user_data(res);
    if (shape < WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT || shape > XWM_CURSOR_SHAPE_MAX) {
        wl_resource_post_error(res, WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE,
                               "invalid cursor shape %u", shape);
        return;
    }
    if (!dev->pointer || !seat_cursor_serial_ok(dev->state, dev->pointer, serial)) return;
    seat_set_cursor_shape(dev->state, shape);
}

static const struct wp_cursor_shape_device_v1_interface device_impl = {
    .destroy   = device_destroy,
    .set_shape = device_set_shape,
};

static void make_device(wl_client *client, wl_resource *mgr, uint32_t id, wl_resource *pointer)
{
    auto *res = wl_resource_create(client, &wp_cursor_shape_device_v1_interface,
                                   wl_resource_get_version(mgr), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto *dev  = new shape_device{};
    dev->state = (struct xwm_state *)wl_resource_get_user_data(mgr);
    wl_list_init(&dev->pointer_destroy.link);
    if (pointer) {
        dev->pointer                = pointer;
        dev->pointer_destroy.notify = device_pointer_destroyed;
        wl_resource_add_destroy_listener(pointer, &dev->pointer_destroy);
    }
    wl_resource_set_implementation(res, &device_impl, dev, device_destroy_resource);
}

static void mgr_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void mgr_get_pointer(wl_client *client, wl_resource *res, uint32_t id, wl_resource *pointer)
{
    make_device(client, res, id, pointer);
}

static void mgr_get_tablet_tool(wl_client *client, wl_resource *res, uint32_t id, wl_resource *)
{
    make_device(client, res, id, nullptr);
}

static const struct wp_cursor_shape_manager_v1_interface mgr_impl = {
    .destroy            = mgr_destroy,
    .get_pointer        = mgr_get_pointer,
    .get_tablet_tool_v2 = mgr_get_tablet_tool,
};

static void mgr_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    auto *res = wl_resource_create(client, &wp_cursor_shape_manager_v1_interface, (int)version, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &mgr_impl, data, nullptr);
}

void cursor_shape_global_create(struct xwm_state *state)
{
    wl_global_create(state->display, &wp_cursor_shape_manager_v1_interface, 1, state, mgr_bind);
}
