#include "primary_selection.hpp"
#include "data_device.hpp"
#include "seat.hpp"
#include "session.hpp"
#include "state.hpp"
#include "../common/wire.hpp"
#include "primary-selection-unstable-v1-server.h"

#include <string.h>
#include <unistd.h>

#include <algorithm>

struct psel_source {
    struct xwm_state        *state;
    std::vector<std::string> mimes;
};

struct psel_device {
    struct wl_resource *resource;
    struct wl_client   *client;
    struct xwm_state   *state;
    struct wl_list      link; // state->primary_devices
};

// ---------------------------------------------------------------------------
// Sources (an app's selection)
// ---------------------------------------------------------------------------
static void source_offer(wl_client *, wl_resource *res, const char *mime)
{
    auto *src = (psel_source *)wl_resource_get_user_data(res);
    // Only MIME types that fit PSEL_REQ can be asked for.
    if (strlen(mime) < sizeof(xwm_sel_req::mime)) src->mimes.emplace_back(mime);
}

static void source_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static const struct zwp_primary_selection_source_v1_interface source_impl = {
    .offer   = source_offer,
    .destroy = source_destroy,
};

static void source_resource_destroy(wl_resource *res)
{
    auto *src = (psel_source *)wl_resource_get_user_data(res);
    if (src->state->psel_source == res) {
        src->state->psel_source = nullptr;
        session_send_sel_clear(src->state, XWM_SEL_PRIMARY);
    }
    delete src;
}

// ---------------------------------------------------------------------------
// Offers (the real compositor's selection, made by the server)
// ---------------------------------------------------------------------------
static void offer_receive(wl_client *, wl_resource *res, const char *mime, int32_t fd)
{
    auto       *state = (struct xwm_state *)wl_resource_get_user_data(res);
    const auto &m     = state->incoming_primary_mimes;
    if (std::find(m.begin(), m.end(), mime) == m.end()) {
        close(fd); // not (or no longer) offered: EOF
        return;
    }
    data_device_request_incoming(state, XWM_SEL_PRIMARY, mime, fd);
}

static void offer_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static const struct zwp_primary_selection_offer_v1_interface offer_impl = {
    .receive = offer_receive,
    .destroy = offer_destroy,
};

// Tell a device about the real compositor's selection (none: cleared).
static void send_incoming(psel_device *dev)
{
    struct xwm_state *state = dev->state;
    if (state->incoming_primary_mimes.empty()) {
        zwp_primary_selection_device_v1_send_selection(dev->resource, nullptr);
        return;
    }
    auto *offer = wl_resource_create(dev->client, &zwp_primary_selection_offer_v1_interface,
                                     wl_resource_get_version(dev->resource), 0);
    if (!offer) return;
    wl_resource_set_implementation(offer, &offer_impl, state, nullptr);
    zwp_primary_selection_device_v1_send_data_offer(dev->resource, offer);
    for (auto &mime : state->incoming_primary_mimes)
        zwp_primary_selection_offer_v1_send_offer(offer, mime.c_str());
    zwp_primary_selection_device_v1_send_selection(dev->resource, offer);
}

void primary_selection_set_incoming(struct xwm_state *state, const std::vector<std::string> &mimes)
{
    state->incoming_primary_mimes = mimes;
    psel_device *dev;
    wl_list_for_each(dev, &state->primary_devices, link)
    {
        if (seat_has_keyboard_focus(state, dev->client)) send_incoming(dev);
    }
}

void primary_selection_focus_client(struct xwm_state *state, struct wl_client *client)
{
    psel_device *dev;
    wl_list_for_each(dev, &state->primary_devices, link)
    {
        if (dev->client == client) send_incoming(dev);
    }
}

// ---------------------------------------------------------------------------
// Devices
// ---------------------------------------------------------------------------
static void device_set_selection(wl_client *client, wl_resource *res, wl_resource *source_res,
                                 uint32_t serial)
{
    auto             *dev   = (psel_device *)wl_resource_get_user_data(res);
    struct xwm_state *state = dev->state;
    // As for the clipboard: the keyboard-focused client, or one quoting a
    // recent input serial it was sent.
    bool focused = state->keyboard_focus && wl_resource_get_client(state->keyboard_focus) == client;
    if (!focused && !seat_input_serial_ok(state, client, serial)) {
        if (source_res) zwp_primary_selection_source_v1_send_cancelled(source_res);
        return;
    }
    if (state->psel_source && state->psel_source != source_res)
        zwp_primary_selection_source_v1_send_cancelled(state->psel_source);
    state->psel_source = source_res;
    if (!source_res) {
        session_send_sel_clear(state, XWM_SEL_PRIMARY);
        return;
    }

    auto                *src   = (psel_source *)wl_resource_get_user_data(source_res);
    uint32_t             count = (uint32_t)src->mimes.size();
    std::vector<uint8_t> payload(sizeof(xwm_sel_offer_hdr));
    memcpy(payload.data(), &count, sizeof(count));
    for (auto &m : src->mimes) {
        payload.insert(payload.end(), m.begin(), m.end());
        payload.push_back(0);
    }
    session_send_sel_offer(state, XWM_SEL_PRIMARY, payload.data(), (uint32_t)payload.size());
}

static void device_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static const struct zwp_primary_selection_device_v1_interface device_impl = {
    .set_selection = device_set_selection,
    .destroy       = device_destroy,
};

static void device_resource_destroy(wl_resource *res)
{
    auto *dev = (psel_device *)wl_resource_get_user_data(res);
    wl_list_remove(&dev->link);
    delete dev;
}

// ---------------------------------------------------------------------------
// Manager
// ---------------------------------------------------------------------------
static void mgr_create_source(wl_client *client, wl_resource *res, uint32_t id)
{
    auto *r = wl_resource_create(client, &zwp_primary_selection_source_v1_interface,
                                 wl_resource_get_version(res), id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    auto *src  = new psel_source{};
    src->state = (struct xwm_state *)wl_resource_get_user_data(res);
    wl_resource_set_implementation(r, &source_impl, src, source_resource_destroy);
}

static void mgr_get_device(wl_client *client, wl_resource *res, uint32_t id, wl_resource *)
{
    auto *r = wl_resource_create(client, &zwp_primary_selection_device_v1_interface,
                                 wl_resource_get_version(res), id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    auto *dev     = new psel_device{};
    dev->resource = r;
    dev->client   = client;
    dev->state    = (struct xwm_state *)wl_resource_get_user_data(res);
    wl_list_insert(&dev->state->primary_devices, &dev->link);
    wl_resource_set_implementation(r, &device_impl, dev, device_resource_destroy);
    // As for the clipboard: only the keyboard-focused client is told now,
    // others when they get focus.
    if (!dev->state->incoming_primary_mimes.empty() && seat_has_keyboard_focus(dev->state, client))
        send_incoming(dev);
}

static void mgr_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static const struct zwp_primary_selection_device_manager_v1_interface mgr_impl = {
    .create_source = mgr_create_source,
    .get_device    = mgr_get_device,
    .destroy       = mgr_destroy,
};

static void mgr_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    auto *res = wl_resource_create(client, &zwp_primary_selection_device_manager_v1_interface,
                                   (int)version, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &mgr_impl, data, nullptr);
}

void primary_selection_global_create(struct xwm_state *state)
{
    wl_list_init(&state->primary_devices);
    wl_global_create(state->display, &zwp_primary_selection_device_manager_v1_interface, 1, state,
                     mgr_bind);
}
