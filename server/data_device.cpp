#include "data_device.hpp"
#include "state.hpp"
#include <wayland-server.h>
#include <algorithm>
#include <iostream>

// ---------------------------------------------------------------------------
// wl_data_source stubs
// ---------------------------------------------------------------------------
static void ds_offer(wl_client *, wl_resource *, const char *) {}
static void ds_destroy(wl_client *, wl_resource *res)
{
    wl_resource_destroy(res);
}
static void ds_set_actions(wl_client *, wl_resource *, uint32_t) {}

static const struct wl_data_source_interface data_source_impl = {
    .offer       = ds_offer,
    .destroy     = ds_destroy,
    .set_actions = ds_set_actions,
};

// ---------------------------------------------------------------------------
// wl_data_device stubs
// ---------------------------------------------------------------------------
static void dd_start_drag(wl_client *, wl_resource *, wl_resource *,
                           wl_resource *, wl_resource *, uint32_t) {}
static void dd_set_selection(wl_client *, wl_resource *, wl_resource *,
                              uint32_t) {}
static void dd_release(wl_client *, wl_resource *res)
{
    wl_resource_destroy(res);
}

static const struct wl_data_device_interface data_device_impl = {
    .start_drag    = dd_start_drag,
    .set_selection = dd_set_selection,
    .release       = dd_release,
};

// ---------------------------------------------------------------------------
// wl_data_device_manager
// ---------------------------------------------------------------------------
static void ddm_create_data_source(wl_client *client, wl_resource *res,
                                    uint32_t id)
{
    auto *r = wl_resource_create(client, &wl_data_source_interface,
                  std::min((uint32_t)wl_resource_get_version(res), 3U), id);
    wl_resource_set_implementation(r, &data_source_impl, nullptr, nullptr);
}

static void ddm_get_data_device(wl_client *client, wl_resource *res,
                                 uint32_t id, wl_resource * /*seat*/)
{
    auto *r = wl_resource_create(client, &wl_data_device_interface,
                  std::min((uint32_t)wl_resource_get_version(res), 3U), id);
    wl_resource_set_implementation(r, &data_device_impl, nullptr, nullptr);
}

static const struct wl_data_device_manager_interface ddm_impl = {
    .create_data_source = ddm_create_data_source,
    .get_data_device    = ddm_get_data_device,
};

static void ddm_bind(wl_client *client, void * /*data*/,
                     uint32_t version, uint32_t id)
{
    uint32_t v = std::min(version, 3U);
    auto *res = wl_resource_create(client, &wl_data_device_manager_interface,
                                   v, id);
    wl_resource_set_implementation(res, &ddm_impl, nullptr, nullptr);
    std::cout << "data_device_manager: bind version=" << v << std::endl;
}

void data_device_global_create(struct xwm_state *state)
{
    wl_global_create(state->display,
                     &wl_data_device_manager_interface, 3,
                     state, ddm_bind);
}
