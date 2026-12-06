#include "presentation.hpp"
#include "compositor.hpp"
#include "state.hpp"
#include "../common/log.hpp"
#include "presentation-time-server.h"

#include <iostream>

static void feedback_destroyed(wl_resource *fb) { wl_list_remove(wl_resource_get_link(fb)); }

static void presentation_destroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

static void presentation_feedback(wl_client *client, wl_resource *res, wl_resource *surface_res,
                                  uint32_t callback)
{
    auto *fb = wl_resource_create(client, &wp_presentation_feedback_interface,
                                  wl_resource_get_version(res), callback);
    if (!fb) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(fb, nullptr, nullptr, feedback_destroyed);
    auto *d = (xwm_surface_data *)wl_resource_get_user_data(surface_res);
    wl_list_insert(d->pending.presentation_feedback.prev, wl_resource_get_link(fb));
}

static const struct wp_presentation_interface presentation_impl = {
    .destroy  = presentation_destroy,
    .feedback = presentation_feedback,
};

static void presentation_bind(wl_client *client, void *, uint32_t version, uint32_t id)
{
    auto *res = wl_resource_create(client, &wp_presentation_interface, (int)version, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &presentation_impl, nullptr, nullptr);
    wp_presentation_send_clock_id(res, CLOCK_MONOTONIC);
}

void presentation_global_create(struct xwm_state *state)
{
    wl_global_create(state->display, &wp_presentation_interface, 1, state, presentation_bind);
}

void presentation_discard(struct wl_list *list)
{
    wl_resource *fb, *tmp;
    wl_resource_for_each_safe(fb, tmp, list)
    {
        wp_presentation_feedback_send_discarded(fb);
        wl_resource_destroy(fb);
    }
}

void presentation_commit(struct wl_list *pending, struct wl_list *current, bool new_content)
{
    if (new_content) presentation_discard(current);
    wl_list_insert_list(current->prev, pending);
    wl_list_init(pending);
}

void presentation_present(struct wl_list *list, const struct timespec &now, uint32_t refresh_ns,
                          uint64_t seq)
{
    const uint64_t sec = (uint64_t)now.tv_sec;
    wl_resource   *fb, *tmp;
    wl_resource_for_each_safe(fb, tmp, list)
    {
        wp_presentation_feedback_send_presented(fb, (uint32_t)(sec >> 32), (uint32_t)sec,
                                                (uint32_t)now.tv_nsec, refresh_ns,
                                                (uint32_t)(seq >> 32), (uint32_t)seq, 0);
        wl_resource_destroy(fb);
    }
}
