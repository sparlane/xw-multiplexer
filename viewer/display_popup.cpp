#include "display.hpp"
#include "connection.hpp"
#include "display_impl.hpp"
#include "input.hpp"
#include "picker.hpp"
#include "../common/wire.hpp"
#include "../xdg-shell-client.h"
#include "../viewporter-client.h"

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

// Popups: shown as subsurfaces of their parent, or (--real-popups) as real
// xdg_popups placed by the real compositor.

// ---------------------------------------------------------------------------
// Popup subsurface helpers
// ---------------------------------------------------------------------------
void popup_destroy_wayland(ViewerDisplayImpl *impl, ViewerPopup &pop)
{
    if (pop.wl_surf) impl->wl_to_xwm_id.erase(pop.wl_surf);
    shm_clear(pop.bufs);
    if (pop.xdg_pop) {
        xdg_popup_destroy(pop.xdg_pop);
        pop.xdg_pop = nullptr;
    }
    if (pop.xdg_surf) {
        xdg_surface_destroy(pop.xdg_surf);
        pop.xdg_surf = nullptr;
    }
    impl->real_popup_refs.erase(pop.id);
    if (pop.viewport) {
        wp_viewport_destroy(pop.viewport);
        pop.viewport = nullptr;
    }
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
void apply_input_region(ViewerDisplayImpl *impl, uint32_t id, wl_surface *surf, bool commit)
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

// Restack the subsurfaces shown on `parent_id` as its SURFACE_STACK says
// (from the parent outwards, each right above or below the previous one
// shown), and commit the parent, which applies it.  Popups that aren't in
// the list keep their place.
static void popup_apply_stack(ViewerDisplayImpl *impl, uint32_t parent_id)
{
    auto so = impl->stack_orders.find(parent_id);
    if (so == impl->stack_orders.end()) return;
    wl_surface *parent = popup_parent_surface(impl, parent_id);
    if (!parent) return;
    const auto &ids = so->second;
    auto        at  = std::find(ids.begin(), ids.end(), parent_id);
    if (at == ids.end()) return;
    auto shown = [&](uint32_t id) -> ViewerPopup * {
        auto it = impl->popups.find(id);
        if (it == impl->popups.end() || it->second.parent_id != parent_id || !it->second.subsurface)
            return nullptr;
        return &it->second;
    };
    wl_surface *ref = parent;
    for (auto it = at + 1; it != ids.end(); ++it)
        if (ViewerPopup *p = shown(*it)) {
            wl_subsurface_place_above(p->subsurface, ref);
            ref = p->wl_surf;
        }
    ref = parent;
    for (auto it = std::make_reverse_iterator(at); it != ids.rend(); ++it)
        if (ViewerPopup *p = shown(*it)) {
            wl_subsurface_place_below(p->subsurface, ref);
            ref = p->wl_surf;
        }
    wl_surface_commit(parent);
    wl_display_flush(impl->display);
}

void popup_set_stack(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    xwm_surface_stack hdr;
    if (payload.size() < sizeof(hdr)) return;
    memcpy(&hdr, payload.data(), sizeof(hdr));
    if (hdr.count > XWM_MAX_STACK_ENTRIES ||
        payload.size() < sizeof(hdr) + (size_t)hdr.count * sizeof(uint32_t)) {
        fprintf(stderr, "xw-view: bad SURFACE_STACK, discarding\n");
        return;
    }
    std::vector<uint32_t> ids(hdr.count);
    if (!ids.empty())
        memcpy(ids.data(), payload.data() + sizeof(hdr), ids.size() * sizeof(uint32_t));
    impl->stack_orders[hdr.parent_id] = std::move(ids);
    popup_apply_stack(impl, hdr.parent_id);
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
    popup_apply_stack(impl, pop.parent_id);
}

// Tear down the Wayland objects of the popups placed on `parent_id` (and
// theirs): their parent surface is going away.  The entries stay, so they
// can't outlive it on screen.  Iterative, and each popup is visited once, so
// neither a deep chain nor a parent cycle can exhaust the stack.
void popup_destroy_children(ViewerDisplayImpl *impl, uint32_t parent_id)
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
static bool popup_showing_children = false;
void        popup_show_children(ViewerDisplayImpl *impl, uint32_t parent_id)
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
static void real_geometry_origin(ViewerDisplayImpl *impl, uint32_t id, int32_t *x, int32_t *y);

static void real_popup_surface_configure(void *data, xdg_surface *xs, uint32_t serial)
{
    auto *ref = (ViewerDisplayImpl::RealPopupRef *)data;
    xdg_surface_ack_configure(xs, serial);
    ViewerPopup *pop = real_popup_from(data);
    if (!pop) return;
    pop->configure_serial = serial;
    bool first            = !pop->configured;
    pop->configured       = true;
    int32_t gx, gy; // the configure is relative to the parent's real geometry
    real_geometry_origin(ref->impl, pop->parent_id, &gx, &gy);
    popup_placed_reply(ref->impl, pop->id, pop->place_token, true,
                       (int32_t)((int64_t)pop->cfg_x + gx), (int32_t)((int64_t)pop->cfg_y + gy),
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

// Where the real compositor takes a window's geometry to start, in the
// coordinates of its image: what we set (SURFACE_GEOMETRY), else the image's
// origin.  Positioner anchor rects and popup configures are relative to it.
static void real_geometry_origin(ViewerDisplayImpl *impl, uint32_t id, int32_t *x, int32_t *y)
{
    auto it = impl->window_geometries.find(id);
    *x      = it != impl->window_geometries.end() ? it->second.x : 0;
    *y      = it != impl->window_geometries.end() ? it->second.y : 0;
}

// A real popup's own window geometry (SURFACE_GEOMETRY, protocol 23), set
// for its next commit.
void popup_apply_geometry(ViewerDisplayImpl *impl, ViewerPopup &pop)
{
    auto it = impl->window_geometries.find(pop.id);
    if (pop.real && pop.xdg_surf && it != impl->window_geometries.end())
        xdg_surface_set_window_geometry(pop.xdg_surf, it->second.x, it->second.y, it->second.width,
                                        it->second.height);
}

// The latest configure serial of the parent's real xdg_surface (0: none).
static uint32_t real_parent_serial(ViewerDisplayImpl *impl, uint32_t parent_id)
{
    auto tl = impl->surfaces.find(parent_id);
    if (tl != impl->surfaces.end()) return tl->second->configure_serial;
    auto pp = impl->popups.find(parent_id);
    return pp != impl->popups.end() && pp->second.real ? pp->second.configure_serial : 0;
}

static xdg_positioner *real_positioner(ViewerDisplayImpl *impl, const xwm_popup_place &m,
                                       const xwm_popup_place_parent &parent)
{
    int32_t gx, gy; // the anchor rect is in the parent's image coordinates
    real_geometry_origin(impl, m.parent_id, &gx, &gy);
    xdg_positioner *p = xdg_wm_base_create_positioner(impl->wm_base);
    xdg_positioner_set_size(p, m.width, m.height);
    xdg_positioner_set_anchor_rect(p, (int32_t)((int64_t)m.anchor_x - gx),
                                   (int32_t)((int64_t)m.anchor_y - gy), std::max(m.anchor_w, 0),
                                   std::max(m.anchor_h, 0));
    xdg_positioner_set_anchor(p, m.anchor);
    xdg_positioner_set_gravity(p, m.gravity);
    xdg_positioner_set_constraint_adjustment(p, m.constraint_adjustment);
    xdg_positioner_set_offset(p, m.offset_x, m.offset_y);
    if ((m.flags & XWM_POPUP_PLACE_REACTIVE) &&
        xdg_positioner_get_version(p) >= XDG_POSITIONER_SET_REACTIVE_SINCE_VERSION)
        xdg_positioner_set_reactive(p);
    // The parent's coming size and the configure it answers: the app's
    // parent configure was ours, sent on from the real one we got last.
    if (xdg_positioner_get_version(p) >= XDG_POSITIONER_SET_PARENT_SIZE_SINCE_VERSION) {
        if (parent.parent_width > 0 && parent.parent_height > 0)
            xdg_positioner_set_parent_size(p, parent.parent_width, parent.parent_height);
        const uint32_t serial = real_parent_serial(impl, m.parent_id);
        if ((m.flags & XWM_POPUP_PLACE_PARENT_CONFIGURE) && serial)
            xdg_positioner_set_parent_configure(p, serial);
    }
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

void handle_popup_place(ViewerDisplayImpl *impl, const xwm_popup_place &m,
                        const xwm_popup_place_parent &parent_ext)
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
        xdg_positioner *p = real_positioner(impl, m, parent_ext);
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
    xdg_positioner *p = real_positioner(impl, m, parent_ext);
    pop.xdg_pop       = xdg_surface_get_popup(pop.xdg_surf, parent, p);
    xdg_positioner_destroy(p);
    xdg_popup_add_listener(pop.xdg_pop, &real_popup_listener, ref.get());
    if ((m.flags & XWM_POPUP_PLACE_GRAB) && impl->seat && impl->last_input_serial)
        xdg_popup_grab(pop.xdg_pop, impl->seat, impl->last_input_serial);
    apply_input_region(impl, pop.id, pop.wl_surf, false);
    popup_apply_geometry(impl, pop);
    impl->wl_to_xwm_id[pop.wl_surf] = pop.id;
    wl_surface_commit(pop.wl_surf); // initial commit: the compositor configures it
    wl_display_flush(impl->display);
}

// XWM_MSG_POPUP_POSITION: the app repositioned a popup.  A subsurface's
// position is applied on its parent's next commit.
void popup_move(ViewerDisplayImpl *impl, uint32_t id, int32_t x, int32_t y)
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

void popup_render_frame(ViewerDisplayImpl *impl, ViewerPopup &pop, uint32_t width, uint32_t height,
                        uint32_t scale, const uint8_t *pixels, const std::vector<xwm_rect> *rects)
{
    static const std::vector<xwm_rect> everything;
    if (width > MAX_SURFACE_DIMENSION || height > MAX_SURFACE_DIMENSION) {
        fprintf(stderr, "xw-view: popup %ux%u exceeds dimension limit\n", width, height);
        return;
    }
    pop.bufs.impl = impl;
    pop.bufs.id   = pop.id;
    shm_note_damage(pop.bufs, width, height, rects ? *rects : everything);

    bool created = false;
    if (pop.real) {
        if (!pop.configured) return; // shown from the framebuffer once configured
    } else if (!pop.wl_surf) {
        popup_create_subsurface(impl, pop);
        created = pop.wl_surf != nullptr;
    }
    if (!pop.wl_surf) return;
    pop.width  = width;
    pop.height = height;

    // Reposition subsurface if position changed
    if (pop.subsurface) wl_subsurface_set_position(pop.subsurface, pop.x, pop.y);

    if (apply_surface_scale(impl, pop.id, pop.wl_surf, pop.viewport, pop.buffer_scale, width,
                            height, scale))
        shm_note_damage(pop.bufs, width, height, everything);
    // No free buffer: drawn from the framebuffer when one is released (the
    // position and scale above still take effect with this commit).
    shm_draw(pop.bufs, pop.wl_surf, pixels);
    wl_surface_commit(pop.wl_surf);
    wl_display_flush(impl->display);
    if (created) popup_show_children(impl, pop.id);
}
