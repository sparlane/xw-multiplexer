#include "display.hpp"
#include "connection.hpp"
#include "display_impl.hpp"
#include "input.hpp"
#include "picker.hpp"
#include "../common/wire.hpp"
#include "../xdg-shell-client.h"

#include <wayland-client.h>
#include <glib-unix.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <string>

// Maximum allowed surface dimension per axis; guards against integer overflow
// in width*height*4 and OOM from malformed/malicious XWM messages.
static constexpr uint32_t MAX_SURFACE_DIMENSION = 16384;
#include <vector>
#include <unordered_map>
#include <iostream>

// ---------------------------------------------------------------------------
// xdg_wm_base listener
// ---------------------------------------------------------------------------
static void wm_base_ping(void *, struct xdg_wm_base *base, uint32_t serial)
{
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_base_listener = {.ping = wm_base_ping};

// ---------------------------------------------------------------------------
// xdg_surface configure listener
// ---------------------------------------------------------------------------
static void xdg_surf_configure(void *data, struct xdg_surface *surf, uint32_t serial)
{
    auto *vs       = (ViewerSurface *)data;
    vs->configured = true;
    if (vs->has_pending_config && vs->impl && vs->impl->conn && !vs->hidden) {
        xwm_surface_configure cfg{};
        cfg.surface_id = vs->id;
        cfg.width      = vs->pending_config_width;
        cfg.height     = vs->pending_config_height;
        cfg.state      = vs->pending_config_state;
        xwm_send(vs->impl->conn->fd(), XWM_MSG_SURFACE_CONFIGURE, &cfg, sizeof(cfg));
        vs->has_pending_config = false;
    }
    xdg_surface_ack_configure(surf, serial);

    // After vs_show() re-creates the xdg_toplevel, reattach the last frame
    if (vs->needs_reattach && vs->buffer && vs->shm_data) {
        vs->needs_reattach = false;
        wl_surface_attach(vs->wl_surf, vs->buffer, 0, 0);
        wl_surface_damage_buffer(vs->wl_surf, 0, 0, (int32_t)vs->width, (int32_t)vs->height);
        wl_surface_commit(vs->wl_surf);
    }
}
static const struct xdg_surface_listener xdg_surf_listener = {
    .configure = xdg_surf_configure,
};

// ---------------------------------------------------------------------------
// xdg_toplevel listeners (minimal)
// ---------------------------------------------------------------------------
static void toplevel_configure(void *data, struct xdg_toplevel *, int32_t width, int32_t height,
                               struct wl_array *states)
{
    auto *vs                  = (ViewerSurface *)data;
    vs->pending_config_width  = width < 0 ? 0 : (uint32_t)width;
    vs->pending_config_height = height < 0 ? 0 : (uint32_t)height;
    vs->pending_config_state  = 0;
    if (states) {
        uint32_t *state = (uint32_t *)states->data;
        for (size_t i = 0; i + sizeof(uint32_t) <= states->size; i += sizeof(uint32_t)) {
            vs->pending_config_state |= state[i / sizeof(uint32_t)];
        }
    }
    vs->has_pending_config = true;
}
static void toplevel_close(void *data, struct xdg_toplevel *)
{
    auto *vs = (ViewerSurface *)data;
    if (!vs || !vs->impl) return;
    if (vs->impl->main_loop)
        g_main_loop_quit(vs->impl->main_loop);
    else
        vs->impl->running = false;
}
static void toplevel_configure_bounds(void *, struct xdg_toplevel *, int32_t, int32_t) {}
static void toplevel_wm_capabilities(void *, struct xdg_toplevel *, struct wl_array *) {}
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure        = toplevel_configure,
    .close            = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities  = toplevel_wm_capabilities,
};

// ---------------------------------------------------------------------------
// Real outputs: tell the server about the one our windows are on
// ---------------------------------------------------------------------------
void display_report_output(ViewerDisplayImpl *impl)
{
    ViewerOutput *o = impl->current_output;
    if (!o) {
        for (auto *cand : impl->outputs)
            if (cand->done && cand->width > 0) {
                o = cand;
                break;
            }
    }
    if (!o || !o->done || o->width <= 0 || o->height <= 0 || !impl->conn) return;

    xwm_viewer_output msg{};
    msg.width          = o->width;
    msg.height         = o->height;
    msg.refresh_mhz    = o->refresh_mhz;
    msg.scale          = std::max(o->scale, 1);
    msg.phys_width_mm  = o->phys_width_mm;
    msg.phys_height_mm = o->phys_height_mm;
    strncpy(msg.make, o->make.c_str(), sizeof(msg.make) - 1);
    strncpy(msg.model, o->model.c_str(), sizeof(msg.model) - 1);
    if (impl->output_sent && memcmp(&msg, &impl->last_output_sent, sizeof(msg)) == 0) return;
    impl->last_output_sent = msg;
    impl->output_sent      = true;
    xwm_send(impl->conn->fd(), XWM_MSG_VIEWER_OUTPUT, &msg, sizeof(msg));
    std::cout << "xw-view: reporting output " << msg.width << "x" << msg.height << " scale "
              << msg.scale << "\n";
}

static void output_geometry(void *data, struct wl_output *, int32_t, int32_t, int32_t pw,
                            int32_t ph, int32_t, const char *make, const char *model, int32_t)
{
    auto *o           = (ViewerOutput *)data;
    o->phys_width_mm  = pw;
    o->phys_height_mm = ph;
    o->make           = make ? make : "";
    o->model          = model ? model : "";
}
static void output_mode(void *data, struct wl_output *, uint32_t flags, int32_t w, int32_t h,
                        int32_t refresh)
{
    auto *o = (ViewerOutput *)data;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    o->width       = w;
    o->height      = h;
    o->refresh_mhz = refresh;
    // Version 1 has no done event (or scale): the current mode is all we get.
    if (wl_output_get_version(o->output) < WL_OUTPUT_DONE_SINCE_VERSION) {
        o->done = true;
        if (!o->impl->current_output || o->impl->current_output == o)
            display_report_output(o->impl);
    }
}
static void output_done(void *data, struct wl_output *)
{
    auto *o = (ViewerOutput *)data;
    o->done = true;
    // Report if it's the output we follow (or we don't follow one yet).
    if (!o->impl->current_output || o->impl->current_output == o) display_report_output(o->impl);
}
static void output_scale(void *data, struct wl_output *, int32_t factor)
{
    ((ViewerOutput *)data)->scale = factor;
}
static void output_name(void *, struct wl_output *, const char *) {}
static void output_description(void *, struct wl_output *, const char *) {}
static const struct wl_output_listener output_listener = {
    .geometry    = output_geometry,
    .mode        = output_mode,
    .done        = output_done,
    .scale       = output_scale,
    .name        = output_name,
    .description = output_description,
};

static ViewerOutput *find_output(ViewerDisplayImpl *impl, struct wl_output *wo)
{
    for (auto *o : impl->outputs)
        if (o->output == wo) return o;
    return nullptr;
}

static bool output_has_window(ViewerDisplayImpl *impl, const ViewerOutput *o)
{
    for (auto &[id, vs] : impl->surfaces) {
        if (vs->hidden) continue;
        for (auto *on : vs->on_outputs)
            if (on == o) return true;
    }
    return false;
}

// Called when windows leave outputs (or go away): if the output we follow
// no longer has any of our windows, follow one that does.  With no windows
// anywhere, keep following the last one.
static void reselect_output(ViewerDisplayImpl *impl)
{
    if (impl->current_output && output_has_window(impl, impl->current_output)) return;
    for (auto &[id, vs] : impl->surfaces) {
        if (vs->hidden || vs->on_outputs.empty()) continue;
        impl->current_output = vs->on_outputs.back();
        display_report_output(impl);
        return;
    }
}

// Viewer windows: follow the output they most recently entered.
static void vs_surface_enter(void *data, struct wl_surface *, struct wl_output *wo)
{
    auto *vs   = (ViewerSurface *)data;
    auto *impl = vs->impl;
    if (ViewerOutput *o = find_output(impl, wo)) {
        if (std::find(vs->on_outputs.begin(), vs->on_outputs.end(), o) == vs->on_outputs.end())
            vs->on_outputs.push_back(o);
        impl->current_output = o;
        display_report_output(impl);
    }
}
static void vs_surface_leave(void *data, struct wl_surface *, struct wl_output *wo)
{
    auto *vs   = (ViewerSurface *)data;
    auto *impl = vs->impl;
    if (ViewerOutput *o = find_output(impl, wo)) {
        vs->on_outputs.erase(std::remove(vs->on_outputs.begin(), vs->on_outputs.end(), o),
                             vs->on_outputs.end());
        reselect_output(impl);
    }
}
static const struct wl_surface_listener vs_surface_listener = {
    .enter                      = vs_surface_enter,
    .leave                      = vs_surface_leave,
    .preferred_buffer_scale     = nullptr,
    .preferred_buffer_transform = nullptr,
};

// ---------------------------------------------------------------------------
// Registry listener
// ---------------------------------------------------------------------------
static void registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface,
                            uint32_t version)
{
    auto *impl = (ViewerDisplayImpl *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        impl->compositor = (wl_compositor *)wl_registry_bind(reg, name, &wl_compositor_interface,
                                                             version < 5 ? version : 5);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        impl->shm = (wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        impl->wm_base = (xdg_wm_base *)wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                                        version < 6 ? version : 6);
        xdg_wm_base_add_listener(impl->wm_base, &wm_base_listener, nullptr);
    } else if (strcmp(iface, wl_subcompositor_interface.name) == 0) {
        impl->subcompositor =
            (wl_subcompositor *)wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        impl->data_device_manager = (wl_data_device_manager *)wl_registry_bind(
            reg, name, &wl_data_device_manager_interface, version < 3 ? version : 3);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        auto *o   = new ViewerOutput{};
        o->name   = name;
        o->impl   = impl;
        o->output = (wl_output *)wl_registry_bind(reg, name, &wl_output_interface,
                                                  version < 4 ? version : 4);
        wl_output_add_listener(o->output, &output_listener, o);
        impl->outputs.push_back(o);
    }
}
static void registry_global_remove(void *data, struct wl_registry *, uint32_t name)
{
    auto *impl = (ViewerDisplayImpl *)data;
    for (auto it = impl->outputs.begin(); it != impl->outputs.end(); ++it) {
        if ((*it)->name != name) continue;
        ViewerOutput *o = *it;
        impl->outputs.erase(it);
        for (auto &[id, vs] : impl->surfaces)
            vs->on_outputs.erase(std::remove(vs->on_outputs.begin(), vs->on_outputs.end(), o),
                                 vs->on_outputs.end());
        if (impl->current_output == o) {
            impl->current_output = nullptr;
            reselect_output(impl);
        }
        if (wl_output_get_version(o->output) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
            wl_output_release(o->output);
        else
            wl_output_destroy(o->output);
        delete o;
        display_report_output(impl); // fall back to another output
        break;
    }
}
static const struct wl_registry_listener registry_listener = {
    .global        = registry_global,
    .global_remove = registry_global_remove,
};

// ---------------------------------------------------------------------------
// SHM buffer helpers
// ---------------------------------------------------------------------------
static bool vs_alloc_shm(ViewerDisplayImpl *impl, ViewerSurface *vs, uint32_t w, uint32_t h)
{
    if (vs->shm_pool) {
        wl_shm_pool_destroy(vs->shm_pool);
        vs->shm_pool = nullptr;
    }
    if (vs->buffer) {
        wl_buffer_destroy(vs->buffer);
        vs->buffer = nullptr;
    }
    if (vs->shm_data) {
        munmap(vs->shm_data, vs->shm_size);
        vs->shm_data = nullptr;
    }
    if (vs->shm_fd >= 0) {
        close(vs->shm_fd);
        vs->shm_fd = -1;
    }

    if (w > MAX_SURFACE_DIMENSION || h > MAX_SURFACE_DIMENSION) {
        fprintf(stderr, "xw-view: surface %ux%u exceeds dimension limit\n", w, h);
        return false;
    }
    vs->shm_size = (size_t)w * h * 4;
    vs->shm_fd   = memfd_create("xwm-viewer-buf", MFD_CLOEXEC);
    if (vs->shm_fd < 0) return false;
    if (ftruncate(vs->shm_fd, (off_t)vs->shm_size) < 0) return false;

    vs->shm_data = mmap(nullptr, vs->shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, vs->shm_fd, 0);
    if (vs->shm_data == MAP_FAILED) {
        vs->shm_data = nullptr;
        return false;
    }

    vs->shm_pool = wl_shm_create_pool(impl->shm, vs->shm_fd, (int32_t)vs->shm_size);
    vs->buffer   = wl_shm_pool_create_buffer(vs->shm_pool, 0, (int32_t)w, (int32_t)h,
                                             (int32_t)(w * 4), WL_SHM_FORMAT_ARGB8888);
    vs->width    = w;
    vs->height   = h;
    return true;
}

// ---------------------------------------------------------------------------
// Popup subsurface helpers
// ---------------------------------------------------------------------------
static void popup_free_shm(ViewerPopup &pop)
{
    if (pop.buffer) {
        wl_buffer_destroy(pop.buffer);
        pop.buffer = nullptr;
    }
    if (pop.shm_pool) {
        wl_shm_pool_destroy(pop.shm_pool);
        pop.shm_pool = nullptr;
    }
    if (pop.shm_data) {
        munmap(pop.shm_data, pop.shm_size);
        pop.shm_data = nullptr;
    }
    if (pop.shm_fd >= 0) {
        close(pop.shm_fd);
        pop.shm_fd = -1;
    }
    pop.shm_size = 0;
}

static void popup_destroy_wayland(ViewerDisplayImpl *impl, ViewerPopup &pop)
{
    if (pop.wl_surf) impl->wl_to_xwm_id.erase(pop.wl_surf);
    popup_free_shm(pop);
    if (pop.xdg_pop) {
        xdg_popup_destroy(pop.xdg_pop);
        pop.xdg_pop = nullptr;
    }
    if (pop.xdg_surf) {
        xdg_surface_destroy(pop.xdg_surf);
        pop.xdg_surf = nullptr;
    }
    impl->real_popup_refs.erase(pop.id);
    pop.real        = false;
    pop.configured  = false;
    pop.place_token = 0;
    if (pop.subsurface) {
        wl_subsurface_destroy(pop.subsurface);
        pop.subsurface = nullptr;
    }
    if (pop.wl_surf) {
        wl_surface_destroy(pop.wl_surf);
        pop.wl_surf = nullptr;
    }
}

// Set the input region recorded for surface `id` on `surf` (the real
// compositor then does the hit-testing).  wl_surface.set_input_region is
// double-buffered: `commit` applies it now, otherwise the surface's next
// commit does.
static void apply_input_region(ViewerDisplayImpl *impl, uint32_t id, wl_surface *surf, bool commit)
{
    auto it = impl->input_regions.find(id);
    if (it == impl->input_regions.end() || !surf) return;
    wl_region *r = nullptr;
    if (!it->second.all) {
        r = wl_compositor_create_region(impl->compositor);
        for (const auto &rc : it->second.rects) wl_region_add(r, rc.x, rc.y, rc.w, rc.h);
    }
    wl_surface_set_input_region(surf, r); // nullptr: the whole surface
    if (r) wl_region_destroy(r);
    if (commit) wl_surface_commit(surf);
}

// The wl_surface a popup is placed on: its parent toplevel's, or its parent
// popup's (nested menus).  nullptr if the parent isn't shown.
static wl_surface *popup_parent_surface(ViewerDisplayImpl *impl, uint32_t parent_id)
{
    auto tl = impl->surfaces.find(parent_id);
    if (tl != impl->surfaces.end()) return tl->second->wl_surf;
    auto pp = impl->popups.find(parent_id);
    if (pp != impl->popups.end()) return pp->second.wl_surf;
    return nullptr;
}

// Positions are relative to the parent's window geometry, which is the
// origin of the parent's (cropped) image here: they map 1:1 to subsurface
// positions.  Created once the parent is shown.
static void popup_create_subsurface(ViewerDisplayImpl *impl, ViewerPopup &pop)
{
    if (!impl->subcompositor) return;
    wl_surface *parent = popup_parent_surface(impl, pop.parent_id);
    if (!parent) return;

    pop.wl_surf = wl_compositor_create_surface(impl->compositor);
    apply_input_region(impl, pop.id, pop.wl_surf, false);
    pop.subsurface = wl_subcompositor_get_subsurface(impl->subcompositor, pop.wl_surf, parent);
    wl_subsurface_set_position(pop.subsurface, pop.x, pop.y);
    wl_subsurface_set_desync(pop.subsurface);

    // Register so ptr_enter can map this wl_surface* → XWM surface ID
    impl->wl_to_xwm_id[pop.wl_surf] = pop.id;
}

static void popup_show_children(ViewerDisplayImpl *impl, uint32_t parent_id);

// Tear down the Wayland objects of the popups placed on `parent_id` (and
// theirs): their parent surface is going away.  The entries stay, so they
// can't outlive it on screen.  Iterative, and each popup is visited once, so
// neither a deep chain nor a parent cycle can exhaust the stack.
static void popup_destroy_children(ViewerDisplayImpl *impl, uint32_t parent_id)
{
    std::vector<uint32_t>        todo{parent_id};
    std::unordered_set<uint32_t> seen{parent_id};
    while (!todo.empty()) {
        uint32_t pid = todo.back();
        todo.pop_back();
        for (auto &[id, child] : impl->popups) {
            if (child.parent_id != pid || !seen.insert(id).second) continue;
            todo.push_back(id);
        }
    }
    // Deepest first: a real xdg_popup must be destroyed before its parent
    // (xdg_wm_base.not_the_topmost_popup).
    std::vector<uint32_t>        order;
    std::vector<uint32_t>        level{parent_id};
    std::unordered_set<uint32_t> visited{parent_id};
    while (!level.empty()) {
        std::vector<uint32_t> next;
        for (uint32_t pid : level)
            for (auto &[id, child] : impl->popups)
                if (child.parent_id == pid && visited.insert(id).second) {
                    order.push_back(id);
                    next.push_back(id);
                }
        level = std::move(next);
    }
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        auto pit = impl->popups.find(*it);
        if (pit != impl->popups.end()) popup_destroy_wayland(impl, pit->second);
    }
}

// `parent_id` was just shown (toplevel created or popup subsurface made):
// show the popups below it whose frames arrived while it wasn't, from their
// framebuffers.  Iterative (popup_render_frame doesn't recurse into here
// while it runs), and a popup is only shown once.
static void popup_render_frame(ViewerDisplayImpl *impl, ViewerPopup &pop, uint32_t width,
                               uint32_t height, uint32_t scale, const uint8_t *pixels);
static bool popup_showing_children = false;
static void popup_show_children(ViewerDisplayImpl *impl, uint32_t parent_id)
{
    if (popup_showing_children) return; // the running call picks these up
    popup_showing_children = true;
    std::vector<uint32_t> parents{parent_id};
    while (!parents.empty()) {
        uint32_t pid = parents.back();
        parents.pop_back();
        std::vector<uint32_t> ids;
        for (auto &[id, child] : impl->popups)
            if (child.parent_id == pid && id != pid && !child.wl_surf) ids.push_back(id);
        for (uint32_t id : ids) {
            auto pit = impl->popups.find(id);
            auto fit = impl->framebuffers.find(id);
            if (pit == impl->popups.end() || fit == impl->framebuffers.end() ||
                fit->second.pixels.empty())
                continue;
            const xwm_framebuffer &fb = fit->second;
            popup_render_frame(impl, pit->second, fb.width, fb.height, fb.scale, fb.pixels.data());
            if (pit->second.wl_surf) parents.push_back(id);
        }
    }
    popup_showing_children = false;
}

// ---------------------------------------------------------------------------
// Real xdg_popups (--real-popups): the server sends POPUP_PLACE, the real
// compositor places the popup on the parent's real xdg_surface, and the
// viewer reports the result (POPUP_PLACED) and dismissals (POPUP_DONE).
// ---------------------------------------------------------------------------
static void popup_placed_reply(ViewerDisplayImpl *impl, uint32_t id, uint32_t token, bool ok,
                               int32_t x = 0, int32_t y = 0, int32_t w = 0, int32_t h = 0)
{
    if (!impl->conn) return;
    xwm_popup_placed m{id, token, ok ? XWM_POPUP_PLACED_OK : XWM_POPUP_PLACED_DECLINED, x, y, w, h};
    xwm_send(impl->conn->fd(), XWM_MSG_POPUP_PLACED, &m, sizeof(m));
}

static ViewerPopup *real_popup_from(void *data)
{
    auto *ref = (ViewerDisplayImpl::RealPopupRef *)data;
    auto  it  = ref->impl->popups.find(ref->id);
    return it != ref->impl->popups.end() && it->second.real ? &it->second : nullptr;
}

static void real_popup_configure(void *data, xdg_popup *, int32_t x, int32_t y, int32_t w,
                                 int32_t h)
{
    if (ViewerPopup *pop = real_popup_from(data)) {
        pop->cfg_x = x;
        pop->cfg_y = y;
        pop->cfg_w = w;
        pop->cfg_h = h;
    }
}
static void real_popup_done(void *data, xdg_popup *)
{
    auto *ref = (ViewerDisplayImpl::RealPopupRef *)data;
    if (!ref->impl->conn) return;
    xwm_popup_done m{ref->id};
    xwm_send(ref->impl->conn->fd(), XWM_MSG_POPUP_DONE, &m, sizeof(m));
}
// A reposition's configure follows its repositioned event: tag it with that
// request's token (an older reposition's configure keeps its own, and the
// server ignores it as stale).
static void real_popup_repositioned(void *data, xdg_popup *, uint32_t token)
{
    if (ViewerPopup *pop = real_popup_from(data)) pop->place_token = token;
}
static const xdg_popup_listener real_popup_listener = {real_popup_configure, real_popup_done,
                                                       real_popup_repositioned};

// The configure sequence ends with xdg_surface.configure: ack it, report the
// geometry (answering a pending POPUP_PLACE, or as an update), and show the
// popup's content if it is already here.
static void real_popup_surface_configure(void *data, xdg_surface *xs, uint32_t serial)
{
    auto *ref = (ViewerDisplayImpl::RealPopupRef *)data;
    xdg_surface_ack_configure(xs, serial);
    ViewerPopup *pop = real_popup_from(data);
    if (!pop) return;
    bool first      = !pop->configured;
    pop->configured = true;
    popup_placed_reply(ref->impl, pop->id, pop->place_token, true, pop->cfg_x, pop->cfg_y,
                       pop->cfg_w, pop->cfg_h);
    pop->place_token = 0;
    if (first) {
        auto fb = ref->impl->framebuffers.find(pop->id);
        if (fb != ref->impl->framebuffers.end() && !fb->second.pixels.empty())
            popup_render_frame(ref->impl, *pop, fb->second.width, fb->second.height,
                               fb->second.scale, fb->second.pixels.data());
        else
            wl_surface_commit(pop->wl_surf); // ack takes effect
    }
    wl_display_flush(ref->impl->display);
}
static const xdg_surface_listener real_popup_surface_listener = {real_popup_surface_configure};

static xdg_positioner *real_positioner(ViewerDisplayImpl *impl, const xwm_popup_place &m)
{
    xdg_positioner *p = xdg_wm_base_create_positioner(impl->wm_base);
    xdg_positioner_set_size(p, m.width, m.height);
    xdg_positioner_set_anchor_rect(p, m.anchor_x, m.anchor_y, std::max(m.anchor_w, 0),
                                   std::max(m.anchor_h, 0));
    xdg_positioner_set_anchor(p, m.anchor);
    xdg_positioner_set_gravity(p, m.gravity);
    xdg_positioner_set_constraint_adjustment(p, m.constraint_adjustment);
    xdg_positioner_set_offset(p, m.offset_x, m.offset_y);
    if ((m.flags & XWM_POPUP_PLACE_REACTIVE) &&
        xdg_positioner_get_version(p) >= XDG_POSITIONER_SET_REACTIVE_SINCE_VERSION)
        xdg_positioner_set_reactive(p);
    return p;
}

// The parent's real xdg_surface, if it is shown as one (a configured,
// visible toplevel, or a configured real popup).
static xdg_surface *real_parent(ViewerDisplayImpl *impl, uint32_t parent_id)
{
    auto tl = impl->surfaces.find(parent_id);
    if (tl != impl->surfaces.end())
        return !tl->second->hidden && tl->second->configured ? tl->second->xdg_surf : nullptr;
    auto pp = impl->popups.find(parent_id);
    if (pp != impl->popups.end() && pp->second.real && pp->second.configured)
        return pp->second.xdg_surf;
    return nullptr;
}

static void handle_popup_place(ViewerDisplayImpl *impl, const xwm_popup_place &m)
{
    // A reactive popup needs a compositor that reconstrains it (positioner v3);
    // otherwise the server keeps placing it.
    const bool reactive_ok = !(m.flags & XWM_POPUP_PLACE_REACTIVE) ||
                             (impl->wm_base && xdg_wm_base_get_version(impl->wm_base) >=
                                                   XDG_POSITIONER_SET_REACTIVE_SINCE_VERSION);
    if (!impl->real_popups || !impl->wm_base || m.width <= 0 || m.height <= 0 || !reactive_ok) {
        popup_placed_reply(impl, m.surface_id, m.token, false);
        return;
    }
    if (m.flags & XWM_POPUP_PLACE_REPOSITION) {
        auto it = impl->popups.find(m.surface_id);
        if (it == impl->popups.end() || !it->second.real || !it->second.xdg_pop ||
            xdg_popup_get_version(it->second.xdg_pop) < XDG_POPUP_REPOSITION_SINCE_VERSION) {
            popup_placed_reply(impl, m.surface_id, m.token, false);
            return;
        }
        xdg_positioner *p = real_positioner(impl, m);
        // (place_token is set by the repositioned event for this token)
        xdg_popup_reposition(it->second.xdg_pop, p, m.token);
        xdg_positioner_destroy(p);
        wl_display_flush(impl->display);
        return;
    }
    xdg_surface *parent = real_parent(impl, m.parent_id);
    if (!parent) {
        popup_placed_reply(impl, m.surface_id, m.token, false);
        return;
    }
    ViewerPopup &pop = impl->popups[m.surface_id];
    popup_destroy_wayland(impl, pop); // e.g. shown as a subsurface before
    pop.id          = m.surface_id;
    pop.parent_id   = m.parent_id;
    pop.real        = true;
    pop.place_token = m.token;
    auto &ref       = impl->real_popup_refs[m.surface_id];
    ref.reset(new ViewerDisplayImpl::RealPopupRef{impl, m.surface_id});

    pop.wl_surf  = wl_compositor_create_surface(impl->compositor);
    pop.xdg_surf = xdg_wm_base_get_xdg_surface(impl->wm_base, pop.wl_surf);
    xdg_surface_add_listener(pop.xdg_surf, &real_popup_surface_listener, ref.get());
    xdg_positioner *p = real_positioner(impl, m);
    pop.xdg_pop       = xdg_surface_get_popup(pop.xdg_surf, parent, p);
    xdg_positioner_destroy(p);
    xdg_popup_add_listener(pop.xdg_pop, &real_popup_listener, ref.get());
    if ((m.flags & XWM_POPUP_PLACE_GRAB) && impl->seat && impl->last_input_serial)
        xdg_popup_grab(pop.xdg_pop, impl->seat, impl->last_input_serial);
    apply_input_region(impl, pop.id, pop.wl_surf, false);
    impl->wl_to_xwm_id[pop.wl_surf] = pop.id;
    wl_surface_commit(pop.wl_surf); // initial commit: the compositor configures it
    wl_display_flush(impl->display);
}

// XWM_MSG_POPUP_POSITION: the app repositioned a popup.  A subsurface's
// position is applied on its parent's next commit.
static void popup_move(ViewerDisplayImpl *impl, uint32_t id, int32_t x, int32_t y)
{
    auto it = impl->popups.find(id);
    if (it == impl->popups.end()) return;
    ViewerPopup &pop = it->second;
    pop.x            = x;
    pop.y            = y;
    if (pop.real) return;        // the real compositor positions it
    if (!pop.subsurface) return; // applied when it's created
    wl_subsurface_set_position(pop.subsurface, x, y);
    if (wl_surface *parent = popup_parent_surface(impl, pop.parent_id)) wl_surface_commit(parent);
    wl_display_flush(impl->display);
}

// Upload new pixel data to the popup subsurface.
static void popup_render_frame(ViewerDisplayImpl *impl, ViewerPopup &pop, uint32_t width,
                               uint32_t height, uint32_t scale, const uint8_t *pixels)
{
    bool created = false;
    if (pop.real) {
        if (!pop.configured) return; // shown from the framebuffer once configured
    } else if (!pop.wl_surf) {
        popup_create_subsurface(impl, pop);
        created = pop.wl_surf != nullptr;
    }
    if (!pop.wl_surf) return;

    if (width > MAX_SURFACE_DIMENSION || height > MAX_SURFACE_DIMENSION) {
        fprintf(stderr, "xw-view: popup %ux%u exceeds dimension limit\n", width, height);
        return;
    }
    size_t new_size = (size_t)width * height * 4;

    if (new_size > pop.shm_size) {
        popup_free_shm(pop);
        pop.shm_size = new_size;
        pop.shm_fd   = memfd_create("xwm-popup-buf", MFD_CLOEXEC);
        if (pop.shm_fd < 0) {
            pop.shm_size = 0;
            return;
        }
        if (ftruncate(pop.shm_fd, (off_t)pop.shm_size) < 0) {
            close(pop.shm_fd);
            pop.shm_fd   = -1;
            pop.shm_size = 0;
            return;
        }
        pop.shm_data =
            mmap(nullptr, pop.shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, pop.shm_fd, 0);
        if (pop.shm_data == MAP_FAILED) {
            pop.shm_data = nullptr;
            close(pop.shm_fd);
            pop.shm_fd   = -1;
            pop.shm_size = 0;
            return;
        }
        pop.shm_pool = wl_shm_create_pool(impl->shm, pop.shm_fd, (int32_t)pop.shm_size);
        pop.buffer   = wl_shm_pool_create_buffer(pop.shm_pool, 0, (int32_t)width, (int32_t)height,
                                                 (int32_t)(width * 4), WL_SHM_FORMAT_ARGB8888);
    } else if (pop.width != width || pop.height != height) {
        // Same pool but different dimensions — recreate buffer only
        if (pop.buffer) {
            wl_buffer_destroy(pop.buffer);
            pop.buffer = nullptr;
        }
        pop.buffer = wl_shm_pool_create_buffer(pop.shm_pool, 0, (int32_t)width, (int32_t)height,
                                               (int32_t)(width * 4), WL_SHM_FORMAT_ARGB8888);
    }

    pop.width  = width;
    pop.height = height;
    memcpy(pop.shm_data, pixels, new_size);

    // Reposition subsurface if position changed
    if (pop.subsurface) wl_subsurface_set_position(pop.subsurface, pop.x, pop.y);

    if (scale < 1 || width % scale || height % scale) scale = 1;
    if (scale != pop.buffer_scale) {
        wl_surface_set_buffer_scale(pop.wl_surf, (int32_t)scale);
        pop.buffer_scale = scale;
    }
    wl_surface_attach(pop.wl_surf, pop.buffer, 0, 0);
    wl_surface_damage_buffer(pop.wl_surf, 0, 0, (int32_t)width, (int32_t)height);
    wl_surface_commit(pop.wl_surf);
    wl_display_flush(impl->display);
    if (created) popup_show_children(impl, pop.id);
}

// ---------------------------------------------------------------------------
// Window filtering helpers
// ---------------------------------------------------------------------------
static bool filter_pattern_matches(const std::string &pattern, const std::string &title,
                                   const std::string &app_id)
{
    auto ci_contains = [](const std::string &haystack, const std::string &needle) {
        return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                           [](unsigned char a, unsigned char b) {
                               return std::tolower(a) == std::tolower(b);
                           }) != haystack.end();
    };
    return ci_contains(title, pattern) || ci_contains(app_id, pattern);
}

// Returns true if, given the current filter config, this pending surface
// should be promoted to a visible window.
static bool pending_should_show(ViewerDisplayImpl *impl, const PendingSurface &ps)
{
    if (!impl->filter_pattern.empty())
        return filter_pattern_matches(impl->filter_pattern, ps.title, ps.app_id);
    // filter_ids case: never put in pending, handled at SURFACE_NEW time
    return true;
}

// ---------------------------------------------------------------------------
// Create a viewer window for a new surface
// ---------------------------------------------------------------------------
static ViewerSurface *vs_create(ViewerDisplayImpl *impl, const xwm_surface_new &sn)
{
    auto *vs               = new ViewerSurface{};
    vs->id                 = sn.surface_id;
    vs->format             = sn.format;
    vs->shm_fd             = -1;
    vs->configured         = false;
    vs->impl               = impl;
    vs->has_pending_config = false;

    vs->wl_surf = wl_compositor_create_surface(impl->compositor);
    wl_surface_add_listener(vs->wl_surf, &vs_surface_listener, vs);
    apply_input_region(impl, vs->id, vs->wl_surf, false);
    vs->xdg_surf = xdg_wm_base_get_xdg_surface(impl->wm_base, vs->wl_surf);
    xdg_surface_add_listener(vs->xdg_surf, &xdg_surf_listener, vs);

    vs->toplevel = xdg_surface_get_toplevel(vs->xdg_surf);
    xdg_toplevel_add_listener(vs->toplevel, &toplevel_listener, vs);
    xdg_toplevel_set_title(vs->toplevel, "xw-view");

    wl_surface_commit(vs->wl_surf);
    wl_display_roundtrip(impl->display); // wait for configure

    if (!vs_alloc_shm(impl, vs, sn.width, sn.height)) {
        std::cerr << "xw-view: shm alloc failed\n";
        delete vs;
        return nullptr;
    }

    impl->wl_to_xwm_id[vs->wl_surf] = vs->id;
    return vs;
}

static void vs_destroy(ViewerSurface *vs)
{
    vs->on_outputs.clear();
    if (vs->impl) reselect_output(vs->impl);
    if (vs->buffer) wl_buffer_destroy(vs->buffer);
    if (vs->shm_pool) wl_shm_pool_destroy(vs->shm_pool);
    if (vs->shm_data) munmap(vs->shm_data, vs->shm_size);
    if (vs->shm_fd >= 0) close(vs->shm_fd);
    if (vs->toplevel) xdg_toplevel_destroy(vs->toplevel);
    if (vs->xdg_surf) xdg_surface_destroy(vs->xdg_surf);
    if (vs->wl_surf) wl_surface_destroy(vs->wl_surf);
    delete vs;
}

static void vs_start_move(ViewerDisplayImpl *impl, uint32_t surface_id)
{
    auto it = impl->surfaces.find(surface_id);
    if (it == impl->surfaces.end()) return;
    if (it->second->hidden || !it->second->toplevel) return;
    if (!impl->seat || impl->last_button_serial == 0) return;
    std::cout << "xw-view: starting move for surface " << surface_id << std::endl;
    xdg_toplevel_move(it->second->toplevel, impl->seat, impl->last_button_serial);
}

static void vs_start_resize(ViewerDisplayImpl *impl, uint32_t surface_id, uint32_t edges)
{
    auto it = impl->surfaces.find(surface_id);
    if (it == impl->surfaces.end()) return;
    if (it->second->hidden || !it->second->toplevel) return;
    if (!impl->seat || impl->last_button_serial == 0) return;
    std::cout << "xw-view: starting resize for surface " << surface_id << " edges=" << edges
              << std::endl;
    xdg_toplevel_resize(it->second->toplevel, impl->seat, impl->last_button_serial, edges);
}

// ---------------------------------------------------------------------------
// Render a received frame into the viewer window
// ---------------------------------------------------------------------------
// pixels: the whole surface.  rects: the parts that changed (nullptr or
// empty = everything); only those are copied and damaged when possible.
static void vs_render_frame(ViewerDisplayImpl *impl, ViewerSurface *vs, const xwm_frame &fr,
                            const uint8_t *pixels, const std::vector<xwm_rect> *rects = nullptr)
{
    if (fr.width > MAX_SURFACE_DIMENSION || fr.height > MAX_SURFACE_DIMENSION) {
        fprintf(stderr, "xw-view: frame %ux%u exceeds dimension limit\n", fr.width, fr.height);
        return;
    }
    size_t pixel_bytes = (size_t)fr.width * fr.height * 4;

    if (vs->hidden) {
        // Track dimensions but don't touch the Wayland objects
        vs->width  = fr.width;
        vs->height = fr.height;
        return;
    }

    bool resized = fr.width != vs->width || fr.height != vs->height;
    if (resized) {
        if (!vs_alloc_shm(impl, vs, fr.width, fr.height)) return;
    }

    // Show scale-N content at its logical size.  A buffer that isn't a
    // multiple of the scale would be a protocol error, so fall back to 1.
    uint32_t scale = fr.buffer_scale;
    if (scale < 1 || fr.width % scale || fr.height % scale) scale = 1;
    if (scale != vs->buffer_scale) {
        wl_surface_set_buffer_scale(vs->wl_surf, (int32_t)scale);
        vs->buffer_scale = scale;
        resized          = true; // logical size changed: redraw everything
    }

    wl_surface_attach(vs->wl_surf, vs->buffer, 0, 0);
    if (!resized && rects && !rects->empty() && pixel_bytes <= vs->shm_size) {
        const size_t stride = (size_t)fr.width * 4;
        for (const auto &r : *rects) {
            for (uint32_t y = r.y; y < (uint32_t)r.y + r.h; ++y) {
                const size_t off = y * stride + (size_t)r.x * 4;
                memcpy((uint8_t *)vs->shm_data + off, pixels + off, (size_t)r.w * 4);
            }
            wl_surface_damage_buffer(vs->wl_surf, r.x, r.y, r.w, r.h);
        }
    } else {
        memcpy(vs->shm_data, pixels, std::min(pixel_bytes, vs->shm_size));
        wl_surface_damage_buffer(vs->wl_surf, 0, 0, (int32_t)vs->width, (int32_t)vs->height);
    }
    wl_surface_commit(vs->wl_surf);
    wl_display_flush(impl->display);
}

void vs_promote_pending(ViewerDisplayImpl *impl, PendingSurface &ps)
{
    auto *vs = vs_create(impl, ps.info);
    if (!vs) return;
    vs->title                          = ps.title;
    vs->app_id                         = ps.app_id;
    impl->surfaces[ps.info.surface_id] = vs;
    popup_show_children(impl, ps.info.surface_id);

    if (!ps.title.empty()) xdg_toplevel_set_title(vs->toplevel, ps.title.c_str());
    if (!ps.app_id.empty()) xdg_toplevel_set_app_id(vs->toplevel, ps.app_id.c_str());

    auto fb_it = impl->framebuffers.find(ps.info.surface_id);
    if (fb_it != impl->framebuffers.end() && !fb_it->second.pixels.empty()) {
        const xwm_framebuffer &fb = fb_it->second;
        xwm_frame              fr{};
        fr.surface_id       = ps.info.surface_id;
        fr.width            = fb.width;
        fr.height           = fb.height;
        fr.format           = fb.format;
        fr.buffer_scale     = fb.scale;
        fr.pixel_data_bytes = (uint32_t)fb.pixels.size();
        vs_render_frame(impl, vs, fr, fb.pixels.data());
    }

    wl_display_flush(impl->display);
}

// ---------------------------------------------------------------------------
// Surface visibility toggle
// ---------------------------------------------------------------------------
void vs_hide(ViewerDisplayImpl *impl, ViewerSurface *vs)
{
    if (vs->hidden) return;
    vs->hidden = true;
    vs->on_outputs.clear();
    reselect_output(impl);
    impl->wl_to_xwm_id.erase(vs->wl_surf);
    if (vs->toplevel) {
        xdg_toplevel_destroy(vs->toplevel);
        vs->toplevel = nullptr;
    }
    if (vs->xdg_surf) {
        xdg_surface_destroy(vs->xdg_surf);
        vs->xdg_surf = nullptr;
    }
    // Unmap the wl_surface by committing without a role
    if (vs->wl_surf) {
        wl_surface_attach(vs->wl_surf, nullptr, 0, 0);
        wl_surface_commit(vs->wl_surf);
    }
    wl_display_flush(impl->display);
}

void vs_show(ViewerDisplayImpl *impl, ViewerSurface *vs)
{
    if (!vs->hidden) return;
    vs->hidden = false;

    // Ensure SHM buffer matches the latest known dimensions
    if (vs->width > 0 && vs->height > 0) {
        size_t needed = (size_t)vs->width * vs->height * 4;
        if (needed != vs->shm_size || !vs->shm_data) vs_alloc_shm(impl, vs, vs->width, vs->height);
    }
    // Restore the surface's current pixels (and their buffer scale, which
    // may have changed while hidden) into the SHM buffer
    auto fb_it = impl->framebuffers.find(vs->id);
    if (fb_it != impl->framebuffers.end() && vs->shm_data) {
        const auto &fb = fb_it->second;
        memcpy(vs->shm_data, fb.pixels.data(), std::min(fb.pixels.size(), vs->shm_size));
        uint32_t scale = fb.scale;
        if (scale < 1 || fb.width % scale || fb.height % scale) scale = 1;
        if (scale != vs->buffer_scale) {
            wl_surface_set_buffer_scale(vs->wl_surf, (int32_t)scale);
            vs->buffer_scale = scale;
        }
    }

    // Recreate the xdg role on the existing wl_surface
    vs->xdg_surf = xdg_wm_base_get_xdg_surface(impl->wm_base, vs->wl_surf);
    xdg_surface_add_listener(vs->xdg_surf, &xdg_surf_listener, vs);
    vs->toplevel = xdg_surface_get_toplevel(vs->xdg_surf);
    xdg_toplevel_add_listener(vs->toplevel, &toplevel_listener, vs);
    if (!vs->title.empty()) xdg_toplevel_set_title(vs->toplevel, vs->title.c_str());
    if (!vs->app_id.empty()) xdg_toplevel_set_app_id(vs->toplevel, vs->app_id.c_str());

    vs->configured     = false;
    vs->needs_reattach = true; // configure callback will reattach the buffer
    wl_surface_commit(vs->wl_surf);
    impl->wl_to_xwm_id[vs->wl_surf] = vs->id;
    wl_display_flush(impl->display);
}

// ---------------------------------------------------------------------------
// Cursor management
// ---------------------------------------------------------------------------
static void vs_update_cursor(ViewerDisplayImpl *impl, const xwm_cursor &hdr, const uint8_t *pixels)
{
    if (!impl->pointer) return;

    if (hdr.width == 0 || hdr.height == 0) {
        wl_pointer_set_cursor(impl->pointer, impl->pointer_serial, nullptr, 0, 0);
        return;
    }

    if (!impl->cursor_surf) impl->cursor_surf = wl_compositor_create_surface(impl->compositor);

    if (hdr.width > MAX_SURFACE_DIMENSION || hdr.height > MAX_SURFACE_DIMENSION) {
        fprintf(stderr, "xw-view: cursor %ux%u exceeds dimension limit\n", hdr.width, hdr.height);
        return;
    }
    size_t size         = (size_t)hdr.width * hdr.height * 4;
    bool   dims_changed = (hdr.width != impl->cursor_width || hdr.height != impl->cursor_height);
    if (size > impl->cursor_size || dims_changed) {
        if (impl->cursor_buf) wl_buffer_destroy(impl->cursor_buf);
        if (size > impl->cursor_size) {
            if (impl->cursor_shm) munmap(impl->cursor_shm, impl->cursor_size);
            if (impl->cursor_fd >= 0) close(impl->cursor_fd);

            impl->cursor_fd = memfd_create("xwm-cursor", MFD_CLOEXEC);
            if (impl->cursor_fd < 0 || ftruncate(impl->cursor_fd, (off_t)size) < 0) {
                fprintf(stderr, "xw-view: cursor shm alloc failed\n");
                if (impl->cursor_fd >= 0) {
                    close(impl->cursor_fd);
                    impl->cursor_fd = -1;
                }
                impl->cursor_size = 0;
                return;
            }
            impl->cursor_shm =
                mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, impl->cursor_fd, 0);
            if (impl->cursor_shm == MAP_FAILED) {
                fprintf(stderr, "xw-view: cursor mmap failed\n");
                close(impl->cursor_fd);
                impl->cursor_fd   = -1;
                impl->cursor_shm  = nullptr;
                impl->cursor_size = 0;
                return;
            }
            impl->cursor_size = size;
        }

        impl->cursor_width  = hdr.width;
        impl->cursor_height = hdr.height;

        struct wl_shm_pool *pool = wl_shm_create_pool(impl->shm, impl->cursor_fd, (int32_t)size);
        impl->cursor_buf =
            wl_shm_pool_create_buffer(pool, 0, (int32_t)hdr.width, (int32_t)hdr.height,
                                      (int32_t)hdr.width * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
    }

    memcpy(impl->cursor_shm, pixels, size);
    // A scale-N cursor shows at its logical size; the hotspot is logical.
    uint32_t scale = hdr.scale;
    if (scale < 1 || scale > XWM_MAX_BUFFER_SCALE || hdr.width % scale || hdr.height % scale)
        scale = 1;
    if (scale != impl->cursor_scale) {
        wl_surface_set_buffer_scale(impl->cursor_surf, (int32_t)scale);
        impl->cursor_scale = scale;
    }
    wl_surface_attach(impl->cursor_surf, impl->cursor_buf, 0, 0);
    wl_surface_damage_buffer(impl->cursor_surf, 0, 0, (int32_t)hdr.width, (int32_t)hdr.height);
    wl_surface_commit(impl->cursor_surf);

    wl_pointer_set_cursor(impl->pointer, impl->pointer_serial, impl->cursor_surf, hdr.hotspot_x,
                          hdr.hotspot_y);
}

// ---------------------------------------------------------------------------
// ViewerDisplay public API
// ---------------------------------------------------------------------------
ViewerDisplay::ViewerDisplay() : impl_(new ViewerDisplayImpl{}) {}

ViewerDisplay::~ViewerDisplay()
{
    input_cleanup(impl_);

    picker_destroy(impl_->picker);
    impl_->picker = nullptr;

    for (auto &[id, vs] : impl_->surfaces) vs_destroy(vs);

    if (impl_->cursor_buf) wl_buffer_destroy(impl_->cursor_buf);
    if (impl_->cursor_shm) munmap(impl_->cursor_shm, impl_->cursor_size);
    if (impl_->cursor_fd >= 0) close(impl_->cursor_fd);
    if (impl_->cursor_surf) wl_surface_destroy(impl_->cursor_surf);

    // Clipboard cleanup
    for (auto &[mime, fd] : impl_->sel_pending_sends) close(fd);
    for (auto &[mime, fd] : impl_->dnd_pending_sends) close(fd);
    if (impl_->sel_source) wl_data_source_destroy(impl_->sel_source);
    if (impl_->dnd_source) wl_data_source_destroy(impl_->dnd_source);
    if (impl_->incoming_offer) wl_data_offer_destroy(impl_->incoming_offer);
    if (impl_->data_device) wl_data_device_release(impl_->data_device);
    if (impl_->data_device_manager) wl_data_device_manager_destroy(impl_->data_device_manager);

    for (auto *o : impl_->outputs) {
        if (wl_output_get_version(o->output) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
            wl_output_release(o->output);
        else
            wl_output_destroy(o->output);
        delete o;
    }
    impl_->outputs.clear();

    if (impl_->wm_base) xdg_wm_base_destroy(impl_->wm_base);
    if (impl_->shm) wl_shm_destroy(impl_->shm);
    if (impl_->subcompositor) wl_subcompositor_destroy(impl_->subcompositor);
    if (impl_->compositor) wl_compositor_destroy(impl_->compositor);
    if (impl_->registry) wl_registry_destroy(impl_->registry);
    if (impl_->display) wl_display_disconnect(impl_->display);
    delete impl_;
}

bool ViewerDisplay::init()
{
    impl_->display = wl_display_connect(nullptr);
    if (!impl_->display) {
        std::cerr << "xw-view: cannot connect to Wayland display\n";
        return false;
    }

    impl_->registry = wl_display_get_registry(impl_->display);
    wl_registry_add_listener(impl_->registry, &registry_listener, impl_);
    wl_display_roundtrip(impl_->display);
    wl_display_roundtrip(impl_->display);

    if (!impl_->compositor || !impl_->shm || !impl_->wm_base) {
        std::cerr << "xw-view: missing required Wayland globals\n";
        return false;
    }
    impl_->running = true;
    impl_->picker  = picker_create(impl_);
    return true;
}

// ---------------------------------------------------------------------------
// Clipboard helpers
// ---------------------------------------------------------------------------

// Parse a MIME list payload (xwm_sel_offer_hdr + null-terminated strings)
static std::vector<std::string> parse_mimes(const uint8_t *payload, size_t len)
{
    if (len < sizeof(xwm_sel_offer_hdr)) return {};
    auto                    *hdr = (const xwm_sel_offer_hdr *)payload;
    const char              *p   = (const char *)(payload + sizeof(xwm_sel_offer_hdr));
    size_t                   rem = len - sizeof(xwm_sel_offer_hdr);
    std::vector<std::string> mimes;
    for (uint32_t i = 0; i < hdr->num_mimes && rem > 0; ++i) {
        size_t l = strnlen(p, rem);
        mimes.emplace_back(p, l);
        p += l + 1;
        rem -= std::min(rem, l + 1);
    }
    return mimes;
}

// Write all bytes from buf[0..len) to fd, then close fd.
static void write_and_close(int fd, const uint8_t *buf, uint32_t len)
{
    if (len > 0) {
        const uint8_t *p    = buf;
        uint32_t       left = len;
        while (left > 0) {
            ssize_t n = write(fd, p, left);
            if (n <= 0) break;
            p += n;
            left -= (uint32_t)n;
        }
    }
    close(fd);
}

// GLib callback: reads data from a pipe opened on an incoming offer and sends
// SEL_FETCHED back to the server.
struct PendingFetch {
    ViewerDisplayImpl   *impl;
    std::string          mime;
    std::vector<uint8_t> data;
    int                  read_fd = -1;
};

static gboolean on_fetch_pipe_readable(gint, GIOCondition cond, gpointer user_data)
{
    auto *pf = (PendingFetch *)user_data;

    if (cond & G_IO_IN) {
        uint8_t buf[4096];
        ssize_t n;
        while ((n = read(pf->read_fd, buf, sizeof(buf))) > 0)
            pf->data.insert(pf->data.end(), buf, buf + (size_t)n);
        if (!(cond & G_IO_HUP) && (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)))
            return G_SOURCE_CONTINUE; // not done yet
    }

    // EOF / HUP: send SEL_FETCHED to server
    close(pf->read_fd);
    pf->read_fd = -1;

    if (pf->impl->conn) {
        xwm_sel_data_hdr hdr{};
        strncpy(hdr.mime, pf->mime.c_str(), sizeof(hdr.mime) - 1);
        hdr.nbytes = (uint32_t)pf->data.size();
        std::vector<uint8_t> payload(sizeof(hdr) + pf->data.size());
        memcpy(payload.data(), &hdr, sizeof(hdr));
        if (!pf->data.empty())
            memcpy(payload.data() + sizeof(hdr), pf->data.data(), pf->data.size());
        xwm_send(pf->impl->conn->fd(), XWM_MSG_SEL_FETCHED, payload.data(),
                 (uint32_t)payload.size());
    }

    delete pf;
    return G_SOURCE_REMOVE;
}

// Create our data source on the real compositor and set_selection.
static void vs_set_selection(ViewerDisplayImpl *impl, const std::vector<std::string> &mimes)
{
    if (!impl->data_device_manager || !impl->data_device) return;

    // Destroy any previous source
    if (impl->sel_source) {
        wl_data_source_destroy(impl->sel_source);
        impl->sel_source = nullptr;
    }
    if (mimes.empty()) {
        // Pass nullptr = clear selection (requires v2 seat serial; use 0 as best-effort)
        wl_data_device_set_selection(impl->data_device, nullptr, 0);
        wl_display_flush(impl->display);
        return;
    }

    impl->sel_source = wl_data_device_manager_create_data_source(impl->data_device_manager);
    if (!impl->sel_source) return;

    // Add MIME types and a source listener (to handle send events from compositor)
    for (auto &m : mimes) wl_data_source_offer(impl->sel_source, m.c_str());

    static const struct wl_data_source_listener sel_source_listener = {
        .target = [](void *, struct wl_data_source *, const char *) {},
        .send =
            [](void *data, struct wl_data_source *, const char *mime, int32_t fd) {
                auto *self = (ViewerDisplayImpl *)data;
                // Real compositor wants data in this MIME type.
                // Store the fd and send SEL_REQ to server; when SEL_DATA arrives we write it.
                self->sel_pending_sends.push_back({std::string(mime), fd});
                if (self->conn) {
                    xwm_sel_req req{};
                    strncpy(req.mime, mime, sizeof(req.mime) - 1);
                    xwm_send(self->conn->fd(), XWM_MSG_SEL_REQ, &req, sizeof(req));
                }
            },
        .cancelled =
            [](void *data, struct wl_data_source *src) {
                auto *self = (ViewerDisplayImpl *)data;
                if (self->sel_source == src) {
                    wl_data_source_destroy(src);
                    self->sel_source = nullptr;
                    // Close any pending send fds
                    for (auto &[m, f] : self->sel_pending_sends) close(f);
                    self->sel_pending_sends.clear();
                }
            },
        .dnd_drop_performed = [](void *, struct wl_data_source *) {},
        .dnd_finished       = [](void *, struct wl_data_source *) {},
        .action             = [](void *, struct wl_data_source *, uint32_t) {},
    };
    wl_data_source_add_listener(impl->sel_source, &sel_source_listener, impl);

    // Use serial 0 (best-effort; some compositors accept this, others may reject)
    wl_data_device_set_selection(impl->data_device, impl->sel_source, 0);
    wl_display_flush(impl->display);
}

// Initiate DnD on the real compositor using our saved button serial.
static void vs_start_dnd(ViewerDisplayImpl *impl, const std::vector<std::string> &mimes,
                         uint32_t actions)
{
    if (!impl->data_device_manager || !impl->data_device) return;
    if (impl->last_button_serial == 0) return;

    // Destroy previous DnD source if any
    if (impl->dnd_source) {
        wl_data_source_destroy(impl->dnd_source);
        impl->dnd_source = nullptr;
        for (auto &[m, f] : impl->dnd_pending_sends) close(f);
        impl->dnd_pending_sends.clear();
    }

    impl->dnd_source = wl_data_device_manager_create_data_source(impl->data_device_manager);
    if (!impl->dnd_source) return;

    for (auto &m : mimes) wl_data_source_offer(impl->dnd_source, m.c_str());
    if (wl_data_source_get_version(impl->dnd_source) >= 3)
        wl_data_source_set_actions(impl->dnd_source, actions);

    static const struct wl_data_source_listener dnd_source_listener = {
        .target = [](void *, struct wl_data_source *, const char *) {},
        .send =
            [](void *data, struct wl_data_source *, const char *mime, int32_t fd) {
                auto *self = (ViewerDisplayImpl *)data;
                self->dnd_pending_sends.push_back({std::string(mime), fd});
                if (self->conn) {
                    xwm_sel_req req{};
                    strncpy(req.mime, mime, sizeof(req.mime) - 1);
                    xwm_send(self->conn->fd(), XWM_MSG_DND_DATA_REQ, &req, sizeof(req));
                }
            },
        .cancelled =
            [](void *data, struct wl_data_source *src) {
                auto *self = (ViewerDisplayImpl *)data;
                if (self->dnd_source == src) {
                    wl_data_source_destroy(src);
                    self->dnd_source = nullptr;
                    for (auto &[m, f] : self->dnd_pending_sends) close(f);
                    self->dnd_pending_sends.clear();
                    // Notify server
                    if (self->conn) xwm_send(self->conn->fd(), XWM_MSG_DND_CANCEL, nullptr, 0);
                }
            },
        .dnd_drop_performed = [](void *, struct wl_data_source *) {},
        .dnd_finished       = [](void *, struct wl_data_source *) {},
        .action             = [](void *, struct wl_data_source *, uint32_t) {},
    };
    wl_data_source_add_listener(impl->dnd_source, &dnd_source_listener, impl);

    // Start the drag. Use no icon surface (nullptr) for simplicity.
    // We need a valid origin surface — use the focused surface if available.
    struct wl_surface *origin = nullptr;
    if (!impl->surfaces.empty()) origin = impl->surfaces.begin()->second->wl_surf;

    wl_data_device_start_drag(impl->data_device, impl->dnd_source, origin, nullptr,
                              impl->last_button_serial);
    wl_display_flush(impl->display);
}

// ---------------------------------------------------------------------------
// XWM message dispatcher — called from picker.cpp's GLib fd source
// ---------------------------------------------------------------------------
void handle_xwm_message(ViewerDisplayImpl *impl, const xwm_msg_header &hdr,
                        std::vector<uint8_t> &payload)
{
    switch ((xwm_msg_type)hdr.msg_type) {
    case XWM_MSG_HELLO: {
        if (payload.size() < sizeof(xwm_hello)) break;
        auto *h = (const xwm_hello *)payload.data();
        if (h->version != XWM_PROTOCOL_VERSION) {
            fprintf(stderr, "xw-view: unsupported protocol version %u (expected %u)\n", h->version,
                    XWM_PROTOCOL_VERSION);
            if (impl->main_loop)
                g_main_loop_quit(impl->main_loop);
            else
                impl->running = false;
            break;
        }
        std::cout << "xw-view: connected to session '" << h->session_name << "'\n";
        break;
    }
    case XWM_MSG_SURFACE_NEW: {
        if (payload.size() < sizeof(xwm_surface_new)) break;
        auto *sn = (const xwm_surface_new *)payload.data();
        if (sn->role == XWM_SURFACE_ROLE_POPUP && impl->popups.count(sn->surface_id) &&
            impl->popups[sn->surface_id].real) {
            ViewerPopup &pop = impl->popups[sn->surface_id];
            pop.x            = sn->popup_x;
            pop.y            = sn->popup_y;
            pop.width        = sn->width;
            pop.height       = sn->height;
        } else if (sn->role == XWM_SURFACE_ROLE_POPUP) {
            ViewerPopup pop{};
            pop.id                       = sn->surface_id;
            pop.parent_id                = sn->parent_id;
            pop.x                        = sn->popup_x;
            pop.y                        = sn->popup_y;
            pop.width                    = sn->width;
            pop.height                   = sn->height;
            impl->popups[sn->surface_id] = pop;
            std::cout << "xw-view: new popup id=" << sn->surface_id << " parent=" << sn->parent_id
                      << " at " << sn->popup_x << "," << sn->popup_y << "\n";
        } else if (!impl->filter_ids.empty()) {
            if (impl->filter_ids.count(sn->surface_id)) {
                std::cout << "xw-view: new surface id=" << sn->surface_id << " " << sn->width << "x"
                          << sn->height << "\n";
                auto *vs = vs_create(impl, *sn);
                if (vs) {
                    impl->surfaces[sn->surface_id] = vs;
                    popup_show_children(impl, sn->surface_id);
                    picker_refresh(impl->picker);
                }
            } else {
                std::cout << "xw-view: ignoring surface id=" << sn->surface_id
                          << " (not in --surface filter)\n";
                impl->ignored_surfaces.insert(sn->surface_id);
            }
        } else if (!impl->filter_pattern.empty()) {
            std::cout << "xw-view: pending surface id=" << sn->surface_id
                      << " (waiting for title match)\n";
            PendingSurface ps{};
            ps.info                                = *sn;
            impl->pending_surfaces[sn->surface_id] = std::move(ps);
            picker_refresh(impl->picker);
        } else {
            std::cout << "xw-view: new surface id=" << sn->surface_id << " " << sn->width << "x"
                      << sn->height << "\n";
            auto *vs = vs_create(impl, *sn);
            if (vs) {
                impl->surfaces[sn->surface_id] = vs;
                popup_show_children(impl, sn->surface_id);
                picker_refresh(impl->picker);
            }
        }
        break;
    }
    case XWM_MSG_SURFACE_DEL: {
        if (payload.size() < sizeof(xwm_surface_del)) break;
        auto *sd = (const xwm_surface_del *)payload.data();
        impl->framebuffers.erase(sd->surface_id);
        impl->ignored_surfaces.erase(sd->surface_id);
        impl->input_regions.erase(sd->surface_id);
        popup_destroy_children(impl, sd->surface_id);
        auto pop_it = impl->popups.find(sd->surface_id);
        if (pop_it != impl->popups.end()) {
            popup_destroy_wayland(impl, pop_it->second);
            impl->popups.erase(pop_it);
            wl_display_flush(impl->display);
            break;
        }
        auto pend_it = impl->pending_surfaces.find(sd->surface_id);
        if (pend_it != impl->pending_surfaces.end()) {
            impl->pending_surfaces.erase(pend_it);
            picker_refresh(impl->picker);
            break;
        }
        auto it = impl->surfaces.find(sd->surface_id);
        if (it != impl->surfaces.end()) {
            impl->wl_to_xwm_id.erase(it->second->wl_surf);
            vs_destroy(it->second);
            impl->surfaces.erase(it);
            picker_refresh(impl->picker);
        }
        break;
    }
    case XWM_MSG_SURFACE_INPUT_REGION: {
        if (payload.size() < sizeof(xwm_surface_input_region)) break;
        xwm_surface_input_region irh;
        memcpy(&irh, payload.data(), sizeof(irh));
        const bool all = irh.flags & XWM_INPUT_REGION_ALL;
        if ((!all && irh.num_rects > XWM_MAX_INPUT_REGION_RECTS) ||
            payload.size() <
                sizeof(irh) + (size_t)(all ? 0 : irh.num_rects) * sizeof(xwm_region_rect)) {
            fprintf(stderr, "xw-view: bad SURFACE_INPUT_REGION, discarding\n");
            break;
        }
        auto &ir = impl->input_regions[irh.surface_id];
        ir.all   = all;
        ir.rects.resize(all ? 0 : irh.num_rects);
        if (!ir.rects.empty())
            memcpy(ir.rects.data(), payload.data() + sizeof(irh),
                   ir.rects.size() * sizeof(xwm_region_rect));
        // Apply to the surface if it's shown (a commit applies it; a toplevel
        // that isn't configured yet picks it up on its first commit).
        auto tl = impl->surfaces.find(irh.surface_id);
        if (tl != impl->surfaces.end())
            apply_input_region(impl, irh.surface_id, tl->second->wl_surf,
                               tl->second->configured && !tl->second->hidden);
        auto pp = impl->popups.find(irh.surface_id);
        if (pp != impl->popups.end() && pp->second.wl_surf)
            apply_input_region(impl, irh.surface_id, pp->second.wl_surf, true);
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_POPUP_ABANDON: {
        // The server places this popup now: replace a real popup with a
        // subsurface (its position follows as POPUP_POSITION).
        if (payload.size() < sizeof(xwm_popup_abandon)) break;
        xwm_popup_abandon m;
        memcpy(&m, payload.data(), sizeof(m));
        auto it = impl->popups.find(m.surface_id);
        if (it == impl->popups.end() || !it->second.real) break;
        popup_destroy_children(impl, m.surface_id); // shown again on the new parent surface
        popup_destroy_wayland(impl, it->second);
        auto fb = impl->framebuffers.find(m.surface_id);
        if (fb != impl->framebuffers.end() && !fb->second.pixels.empty())
            popup_render_frame(impl, it->second, fb->second.width, fb->second.height,
                               fb->second.scale, fb->second.pixels.data());
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_POPUP_PLACE: {
        if (payload.size() < sizeof(xwm_popup_place)) break;
        xwm_popup_place m;
        memcpy(&m, payload.data(), sizeof(m));
        handle_popup_place(impl, m);
        break;
    }
    case XWM_MSG_POPUP_POSITION: {
        if (payload.size() < sizeof(xwm_popup_position)) break;
        xwm_popup_position pp;
        memcpy(&pp, payload.data(), sizeof(pp));
        popup_move(impl, pp.surface_id, pp.x, pp.y);
        break;
    }
    case XWM_MSG_SURFACE_MOVE: {
        if (payload.size() < sizeof(xwm_surface_move)) break;
        auto *sm = (const xwm_surface_move *)payload.data();
        vs_start_move(impl, sm->surface_id);
        break;
    }
    case XWM_MSG_SURFACE_RESIZE: {
        if (payload.size() < sizeof(xwm_surface_resize)) break;
        auto *sr = (const xwm_surface_resize *)payload.data();
        vs_start_resize(impl, sr->surface_id, sr->edges);
        break;
    }
    case XWM_MSG_SURFACE_MAXIMIZE: {
        if (payload.size() < sizeof(xwm_surface_maximize)) break;
        auto *sm = (const xwm_surface_maximize *)payload.data();
        auto  it = impl->surfaces.find(sm->surface_id);
        if (it != impl->surfaces.end() && !it->second->hidden && it->second->toplevel)
            xdg_toplevel_set_maximized(it->second->toplevel);
        break;
    }
    case XWM_MSG_SURFACE_UNMAXIMIZE: {
        if (payload.size() < sizeof(xwm_surface_unmaximize)) break;
        auto *su = (const xwm_surface_unmaximize *)payload.data();
        auto  it = impl->surfaces.find(su->surface_id);
        if (it != impl->surfaces.end() && !it->second->hidden && it->second->toplevel)
            xdg_toplevel_unset_maximized(it->second->toplevel);
        break;
    }
    case XWM_MSG_FRAME: {
        if (payload.size() < sizeof(xwm_frame)) break;
        xwm_frame fhdr;
        memcpy(&fhdr, payload.data(), sizeof(fhdr));
        if (fhdr.width > MAX_SURFACE_DIMENSION || fhdr.height > MAX_SURFACE_DIMENSION) {
            fprintf(stderr, "xw-view: frame %ux%u exceeds dimension limit, discarding\n",
                    fhdr.width, fhdr.height);
            break;
        }
        // Surfaces excluded by --surface: keep nothing for them.
        if (impl->ignored_surfaces.count(fhdr.surface_id)) break;
        // A FRAME before its SURFACE_NEW only shows up as a window if no
        // filter could have excluded it.
        if (!impl->popups.count(fhdr.surface_id) &&
            !impl->pending_surfaces.count(fhdr.surface_id) &&
            !impl->surfaces.count(fhdr.surface_id) &&
            (!impl->filter_ids.empty() || !impl->filter_pattern.empty()))
            break;
        // Apply the update (full frame or damage rects) to this surface's
        // framebuffer; everything below renders from the whole framebuffer.
        xwm_framebuffer      &fb = impl->framebuffers[fhdr.surface_id];
        std::vector<xwm_rect> rects;
        const char           *err = nullptr;
        if (!xwm_apply_frame(fb, payload.data(), payload.size(), &rects, &err)) {
            fprintf(stderr, "xw-view: bad FRAME for surface %u (%s), discarding\n", fhdr.surface_id,
                    err);
            if (fb.pixels.empty()) impl->framebuffers.erase(fhdr.surface_id);
            break;
        }
        xwm_frame full_hdr        = fhdr;
        full_hdr.encoding         = XWM_ENC_RAW;
        full_hdr.num_rects        = 0;
        full_hdr.pixel_data_bytes = (uint32_t)fb.pixels.size();
        const xwm_frame *fr       = &full_hdr;
        const uint8_t   *pixels   = fb.pixels.data();

        auto pop_it = impl->popups.find(fr->surface_id);
        if (pop_it != impl->popups.end()) {
            popup_render_frame(impl, pop_it->second, fr->width, fr->height, fr->buffer_scale,
                               pixels);
            break;
        }

        auto pend_it = impl->pending_surfaces.find(fr->surface_id);
        if (pend_it != impl->pending_surfaces.end()) {
            // Not shown yet: the framebuffer keeps its pixels for promotion.
            break;
        }

        auto it = impl->surfaces.find(fr->surface_id);
        if (it == impl->surfaces.end()) {
            xwm_surface_new sn{fr->surface_id, fr->width, fr->height, fr->format};
            auto           *vs = vs_create(impl, sn);
            if (vs) {
                impl->surfaces[fr->surface_id] = vs;
                popup_show_children(impl, fr->surface_id);
                vs_render_frame(impl, vs, *fr, pixels);
            }
        } else {
            vs_render_frame(impl, it->second, *fr, pixels, &rects);
        }
        break;
    }
    case XWM_MSG_SURFACE_TITLE: {
        if (payload.size() < sizeof(xwm_surface_title)) break;
        auto *st      = (const xwm_surface_title *)payload.data();
        auto  pend_it = impl->pending_surfaces.find(st->surface_id);
        if (pend_it != impl->pending_surfaces.end()) {
            pend_it->second.title = st->title;
            picker_refresh(impl->picker);
            if (pending_should_show(impl, pend_it->second)) {
                std::cout << "xw-view: promoting surface id=" << st->surface_id << " title='"
                          << st->title << "'\n";
                vs_promote_pending(impl, pend_it->second);
                impl->pending_surfaces.erase(pend_it);
                picker_refresh(impl->picker);
            }
            break;
        }
        auto it = impl->surfaces.find(st->surface_id);
        if (it != impl->surfaces.end()) {
            it->second->title = st->title;
            if (!it->second->hidden && it->second->toplevel)
                xdg_toplevel_set_title(it->second->toplevel, st->title);
            wl_display_flush(impl->display);
            picker_refresh(impl->picker);
        }
        break;
    }
    case XWM_MSG_SURFACE_APP_ID: {
        if (payload.size() < sizeof(xwm_surface_app_id)) break;
        auto *sa      = (const xwm_surface_app_id *)payload.data();
        auto  pend_it = impl->pending_surfaces.find(sa->surface_id);
        if (pend_it != impl->pending_surfaces.end()) {
            pend_it->second.app_id = sa->app_id;
            picker_refresh(impl->picker);
            if (pending_should_show(impl, pend_it->second)) {
                std::cout << "xw-view: promoting surface id=" << sa->surface_id << " app-id='"
                          << sa->app_id << "'\n";
                vs_promote_pending(impl, pend_it->second);
                impl->pending_surfaces.erase(pend_it);
                picker_refresh(impl->picker);
            }
            break;
        }
        auto it = impl->surfaces.find(sa->surface_id);
        if (it != impl->surfaces.end()) {
            it->second->app_id = sa->app_id;
            if (!it->second->hidden && it->second->toplevel)
                xdg_toplevel_set_app_id(it->second->toplevel, sa->app_id);
            wl_display_flush(impl->display);
            picker_refresh(impl->picker);
        }
        break;
    }
    case XWM_MSG_CURSOR: {
        if (payload.size() < sizeof(xwm_cursor)) break;
        auto *chdr = (const xwm_cursor *)payload.data();
        if (chdr->width > 0 && chdr->height > 0) {
            size_t expected_px = (size_t)chdr->width * chdr->height * 4;
            if (payload.size() < sizeof(xwm_cursor) + expected_px) {
                fprintf(stderr, "xw-view: CURSOR payload too short (%zu < %zu), discarding\n",
                        payload.size(), sizeof(xwm_cursor) + expected_px);
                break;
            }
        }
        const uint8_t *pixels = payload.data() + sizeof(xwm_cursor);
        vs_update_cursor(impl, *chdr, pixels);
        break;
    }

    // --- Clipboard: outgoing (app clipboard → real compositor) ---
    case XWM_MSG_SEL_OFFER: {
        auto mimes = parse_mimes(payload.data(), payload.size());
        std::cout << "xw-view: incoming selection offer (" << mimes.size() << " MIME types)\n";
        vs_set_selection(impl, mimes);
        break;
    }
    case XWM_MSG_SEL_CLEAR: {
        if (impl->sel_source) {
            wl_data_source_destroy(impl->sel_source);
            impl->sel_source = nullptr;
            for (auto &[m, f] : impl->sel_pending_sends) close(f);
            impl->sel_pending_sends.clear();
        }
        if (impl->data_device) wl_data_device_set_selection(impl->data_device, nullptr, 0);
        wl_display_flush(impl->display);
        break;
    }
    case XWM_MSG_SEL_DATA: {
        // Server delivered clipboard data — write to the pending pipe the real
        // compositor gave us via wl_data_source.send.
        if (payload.size() < sizeof(xwm_sel_data_hdr)) break;
        auto          *dhdr     = (const xwm_sel_data_hdr *)payload.data();
        const uint8_t *data_ptr = payload.data() + sizeof(xwm_sel_data_hdr);
        uint32_t       nbytes =
            std::min(dhdr->nbytes, (uint32_t)(payload.size() - sizeof(xwm_sel_data_hdr)));
        for (auto it = impl->sel_pending_sends.begin(); it != impl->sel_pending_sends.end(); ++it) {
            if (it->first == dhdr->mime) {
                write_and_close(it->second, data_ptr, nbytes);
                impl->sel_pending_sends.erase(it);
                break;
            }
        }
        break;
    }

    // --- Clipboard: incoming (real compositor clipboard → app) ---
    case XWM_MSG_SEL_FETCH: {
        // Server wants data from the real compositor's selection.
        if (payload.size() < sizeof(xwm_sel_req)) break;
        auto *req = (const xwm_sel_req *)payload.data();
        if (!impl->incoming_offer) {
            // No offer — respond with empty data
            xwm_sel_data_hdr dhdr{};
            memcpy(dhdr.mime, req->mime, sizeof(dhdr.mime));
            dhdr.mime[sizeof(dhdr.mime) - 1] = '\0';
            dhdr.nbytes                      = 0;
            xwm_send(impl->conn->fd(), XWM_MSG_SEL_FETCHED, &dhdr, sizeof(dhdr));
            break;
        }
        int pipefd[2];
        if (pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) < 0) break;
        // Clear non-blocking on write end (compositor writes to it)
        int fl = fcntl(pipefd[1], F_GETFL, 0);
        if (fl >= 0) fcntl(pipefd[1], F_SETFL, fl & ~O_NONBLOCK);
        wl_data_offer_receive(impl->incoming_offer, req->mime, pipefd[1]);
        close(pipefd[1]);
        wl_display_flush(impl->display);

        auto *pf    = new PendingFetch{};
        pf->impl    = impl;
        pf->mime    = req->mime;
        pf->read_fd = pipefd[0];
        g_unix_fd_add(pipefd[0], (GIOCondition)(G_IO_IN | G_IO_HUP | G_IO_ERR),
                      on_fetch_pipe_readable, pf);
        break;
    }

    // --- DnD: app → real compositor ---
    case XWM_MSG_DND_START: {
        if (payload.size() < sizeof(xwm_dnd_start_hdr)) break;
        auto *dhdr = (const xwm_dnd_start_hdr *)payload.data();
        // Parse MIME list after the header
        const uint8_t           *p   = payload.data() + sizeof(xwm_dnd_start_hdr);
        size_t                   rem = payload.size() - sizeof(xwm_dnd_start_hdr);
        std::vector<std::string> mimes;
        for (uint32_t i = 0; i < dhdr->num_mimes && rem > 0; ++i) {
            size_t l = strnlen((const char *)p, rem);
            mimes.emplace_back((const char *)p, l);
            p += l + 1;
            rem -= std::min(rem, l + 1);
        }
        std::cout << "xw-view: DnD start (" << mimes.size() << " MIME types)\n";
        vs_start_dnd(impl, mimes, dhdr->actions);
        break;
    }
    case XWM_MSG_DND_CANCEL: {
        if (impl->dnd_source) {
            wl_data_source_destroy(impl->dnd_source);
            impl->dnd_source = nullptr;
            for (auto &[m, f] : impl->dnd_pending_sends) close(f);
            impl->dnd_pending_sends.clear();
        }
        break;
    }
    case XWM_MSG_DND_DATA: {
        // Server delivered DnD data — write to the pending pipe.
        if (payload.size() < sizeof(xwm_sel_data_hdr)) break;
        auto          *dhdr     = (const xwm_sel_data_hdr *)payload.data();
        const uint8_t *data_ptr = payload.data() + sizeof(xwm_sel_data_hdr);
        uint32_t       nbytes =
            std::min(dhdr->nbytes, (uint32_t)(payload.size() - sizeof(xwm_sel_data_hdr)));
        for (auto it = impl->dnd_pending_sends.begin(); it != impl->dnd_pending_sends.end(); ++it) {
            if (it->first == dhdr->mime) {
                write_and_close(it->second, data_ptr, nbytes);
                impl->dnd_pending_sends.erase(it);
                break;
            }
        }
        break;
    }

    default:
        break;
    }
}

void ViewerDisplay::run(ViewerConnection &conn) { picker_run(impl_->picker, &conn); }
