#include "display_impl.hpp"
#include "connection.hpp"
#include "picker.hpp"
#include "../common/log.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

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

static void vs_start_move(ViewerDisplayImpl *impl, uint32_t surface_id)
{
    auto it = impl->surfaces.find(surface_id);
    if (it == impl->surfaces.end()) return;
    if (it->second->hidden || !it->second->toplevel) return;
    if (!impl->seat || impl->last_button_serial == 0) return;
    XWM_LOG_DEBUG << "xw-view: starting move for surface " << surface_id << std::endl;
    xdg_toplevel_move(it->second->toplevel, impl->seat, impl->last_button_serial);
}

static void vs_start_resize(ViewerDisplayImpl *impl, uint32_t surface_id, uint32_t edges)
{
    auto it = impl->surfaces.find(surface_id);
    if (it == impl->surfaces.end()) return;
    if (it->second->hidden || !it->second->toplevel) return;
    if (!impl->seat || impl->last_button_serial == 0) return;
    XWM_LOG_DEBUG << "xw-view: starting resize for surface " << surface_id << " edges=" << edges
                  << std::endl;
    xdg_toplevel_resize(it->second->toplevel, impl->seat, impl->last_button_serial, edges);
}

static void on_surface_new(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_new)) return;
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
        impl->popups[sn->surface_id] = std::move(pop);
        XWM_LOG_DEBUG << "xw-view: new popup id=" << sn->surface_id << " parent=" << sn->parent_id
                      << " at " << sn->popup_x << "," << sn->popup_y << "\n";
    } else if (!impl->filter_ids.empty()) {
        if (impl->filter_ids.count(sn->surface_id)) {
            XWM_LOG_DEBUG << "xw-view: new surface id=" << sn->surface_id << " " << sn->width << "x"
                          << sn->height << "\n";
            auto *vs = vs_create(impl, *sn);
            if (vs) {
                impl->surfaces[sn->surface_id] = vs;
                popup_show_children(impl, sn->surface_id);
                picker_refresh(impl->picker);
            }
        } else {
            XWM_LOG_DEBUG << "xw-view: ignoring surface id=" << sn->surface_id
                          << " (not in --surface filter)\n";
            impl->ignored_surfaces.insert(sn->surface_id);
        }
    } else if (!impl->filter_pattern.empty()) {
        XWM_LOG_DEBUG << "xw-view: pending surface id=" << sn->surface_id
                      << " (waiting for title match)\n";
        PendingSurface ps{};
        ps.info                                = *sn;
        impl->pending_surfaces[sn->surface_id] = std::move(ps);
        picker_refresh(impl->picker);
    } else {
        XWM_LOG_DEBUG << "xw-view: new surface id=" << sn->surface_id << " " << sn->width << "x"
                      << sn->height << "\n";
        auto *vs = vs_create(impl, *sn);
        if (vs) {
            impl->surfaces[sn->surface_id] = vs;
            popup_show_children(impl, sn->surface_id);
            picker_refresh(impl->picker);
        }
    }
}

static void on_surface_del(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_del)) return;
    auto *sd = (const xwm_surface_del *)payload.data();
    XWM_LOG_DEBUG << "xw-view: surface " << sd->surface_id << " gone\n";
    impl->framebuffers.erase(sd->surface_id);
    impl->ignored_surfaces.erase(sd->surface_id);
    impl->input_regions.erase(sd->surface_id);
    impl->stack_orders.erase(sd->surface_id);
    impl->viewports.erase(sd->surface_id);
    impl->window_geometries.erase(sd->surface_id);
    impl->size_limits.erase(sd->surface_id);
    impl->unresponsive.erase(sd->surface_id);
    popup_destroy_children(impl, sd->surface_id);
    auto pop_it = impl->popups.find(sd->surface_id);
    if (pop_it != impl->popups.end()) {
        popup_destroy_wayland(impl, pop_it->second);
        impl->popups.erase(pop_it);
        wl_display_flush(impl->display);
        return;
    }
    auto pend_it = impl->pending_surfaces.find(sd->surface_id);
    if (pend_it != impl->pending_surfaces.end()) {
        impl->pending_surfaces.erase(pend_it);
        picker_refresh(impl->picker);
        return;
    }
    auto it = impl->surfaces.find(sd->surface_id);
    if (it != impl->surfaces.end()) {
        impl->wl_to_xwm_id.erase(it->second->wl_surf);
        vs_destroy(it->second);
        impl->surfaces.erase(it);
        wl_display_flush(impl->display); // else the window stays until the next flush
        picker_refresh(impl->picker);
    }
}

static void on_surface_input_region(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_input_region)) return;
    xwm_surface_input_region irh;
    memcpy(&irh, payload.data(), sizeof(irh));
    const bool all = irh.flags & XWM_INPUT_REGION_ALL;
    if ((!all && irh.num_rects > XWM_MAX_INPUT_REGION_RECTS) ||
        payload.size() <
            sizeof(irh) + (size_t)(all ? 0 : irh.num_rects) * sizeof(xwm_region_rect)) {
        fprintf(stderr, "xw-view: bad SURFACE_INPUT_REGION, discarding\n");
        return;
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
}

static void on_popup_abandon(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    // The server places this popup now: replace a real popup with a
    // subsurface (its position follows as POPUP_POSITION).
    if (payload.size() < sizeof(xwm_popup_abandon)) return;
    xwm_popup_abandon m;
    memcpy(&m, payload.data(), sizeof(m));
    auto it = impl->popups.find(m.surface_id);
    if (it == impl->popups.end() || !it->second.real) return;
    popup_destroy_children(impl, m.surface_id); // shown again on the new parent surface
    popup_destroy_wayland(impl, it->second);
    auto fb = impl->framebuffers.find(m.surface_id);
    if (fb != impl->framebuffers.end() && !fb->second.pixels.empty())
        popup_render_frame(impl, it->second, fb->second.width, fb->second.height, fb->second.scale,
                           fb->second.pixels.data());
    wl_display_flush(impl->display);
}

static void on_popup_place(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_popup_place)) return;
    xwm_popup_place        m;
    xwm_popup_place_parent parent{};
    memcpy(&m, payload.data(), sizeof(m));
    if (payload.size() >= sizeof(m) + sizeof(parent))
        memcpy(&parent, payload.data() + sizeof(m), sizeof(parent));
    handle_popup_place(impl, m, parent);
}

static void on_surface_geometry(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    // Set now, applied by the commit of the FRAME that follows (or the
    // window's first commit).
    xwm_surface_geometry g;
    if (payload.size() < sizeof(g)) return;
    memcpy(&g, payload.data(), sizeof(g));
    if (g.width <= 0 || g.height <= 0) return;
    impl->window_geometries[g.surface_id] = g;
    auto tl                               = impl->surfaces.find(g.surface_id);
    if (tl != impl->surfaces.end() && !tl->second->hidden) vs_apply_geometry(impl, tl->second);
    auto pp = impl->popups.find(g.surface_id);
    if (pp != impl->popups.end()) popup_apply_geometry(impl, pp->second);
}

static void on_surface_size_limits(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    // Like SURFACE_GEOMETRY: set now, applied by the next commit.
    xwm_surface_size_limits l;
    if (payload.size() < sizeof(l)) return;
    memcpy(&l, payload.data(), sizeof(l));
    // Nothing the real compositor would call a protocol error
    auto ok = [](int32_t v) { return v >= 0 && v <= (int32_t)MAX_SURFACE_DIMENSION; };
    if (!ok(l.min_width) || !ok(l.min_height) || !ok(l.max_width) || !ok(l.max_height) ||
        (l.max_width && l.min_width > l.max_width) || (l.max_height && l.min_height > l.max_height))
        return;
    impl->size_limits[l.surface_id] = l;
    auto tl                         = impl->surfaces.find(l.surface_id);
    if (tl != impl->surfaces.end() && !tl->second->hidden) vs_apply_geometry(impl, tl->second);
}

static void on_surface_viewport(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    xwm_surface_viewport v;
    if (payload.size() < sizeof(v)) return;
    memcpy(&v, payload.data(), sizeof(v));
    if (v.src_w <= 0 || v.src_h <= 0 || v.src_x < 0 || v.src_y < 0 || v.dst_w <= 0 ||
        v.dst_h <= 0 || v.dst_w > (int32_t)MAX_SURFACE_DIMENSION ||
        v.dst_h > (int32_t)MAX_SURFACE_DIMENSION)
        impl->viewports.erase(v.surface_id);
    else
        impl->viewports[v.surface_id] = v;
    // Show the frame we have with it (a commit applies it)
    auto fb = impl->framebuffers.find(v.surface_id);
    if (fb == impl->framebuffers.end() || fb->second.pixels.empty()) return;
    const auto &f = fb->second;
    if (auto tl = impl->surfaces.find(v.surface_id); tl != impl->surfaces.end()) {
        ViewerSurface *vs = tl->second;
        if (!vs->configured) return;
        apply_surface_scale(impl, vs->id, vs->wl_surf, vs->viewport, vs->buffer_scale, f.width,
                            f.height, f.scale);
        wl_surface_commit(vs->wl_surf);
    } else if (auto pp = impl->popups.find(v.surface_id); pp != impl->popups.end()) {
        ViewerPopup &pop = pp->second;
        if (!pop.wl_surf || (pop.real && !pop.configured)) return;
        apply_surface_scale(impl, pop.id, pop.wl_surf, pop.viewport, pop.buffer_scale, f.width,
                            f.height, f.scale);
        wl_surface_commit(pop.wl_surf);
    }
    wl_display_flush(impl->display);
}

static void on_popup_position(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_popup_position)) return;
    xwm_popup_position pp;
    memcpy(&pp, payload.data(), sizeof(pp));
    popup_move(impl, pp.surface_id, pp.x, pp.y);
}

static void on_surface_move(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_move)) return;
    auto *sm = (const xwm_surface_move *)payload.data();
    vs_start_move(impl, sm->surface_id);
}

static void on_surface_resize(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_resize)) return;
    auto *sr = (const xwm_surface_resize *)payload.data();
    vs_start_resize(impl, sr->surface_id, sr->edges);
}

static void on_surface_maximize(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_maximize)) return;
    auto *sm = (const xwm_surface_maximize *)payload.data();
    auto  it = impl->surfaces.find(sm->surface_id);
    if (it != impl->surfaces.end() && !it->second->hidden && it->second->toplevel)
        xdg_toplevel_set_maximized(it->second->toplevel);
    wl_display_flush(impl->display);
}

static void on_surface_unmaximize(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_unmaximize)) return;
    auto *su = (const xwm_surface_unmaximize *)payload.data();
    auto  it = impl->surfaces.find(su->surface_id);
    if (it != impl->surfaces.end() && !it->second->hidden && it->second->toplevel)
        xdg_toplevel_unset_maximized(it->second->toplevel);
    wl_display_flush(impl->display);
}

static void on_surface_fullscreen(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_fullscreen)) return;
    xwm_surface_fullscreen sf;
    memcpy(&sf, payload.data(), sizeof(sf));
    auto it = impl->surfaces.find(sf.surface_id);
    if (it == impl->surfaces.end() || it->second->hidden || !it->second->toplevel) return;
    // On the output the real compositor picks (the one the window is on)
    if (sf.fullscreen)
        xdg_toplevel_set_fullscreen(it->second->toplevel, nullptr);
    else
        xdg_toplevel_unset_fullscreen(it->second->toplevel);
    wl_display_flush(impl->display);
}

static void on_surface_decoration(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_decoration)) return;
    xwm_surface_decoration sd;
    memcpy(&sd, payload.data(), sizeof(sd));
    auto it = impl->surfaces.find(sd.surface_id);
    if (it == impl->surfaces.end()) return;
    it->second->decoration_mode = sd.mode;
    vs_apply_decoration(impl, it->second); // the real configure follows
    wl_display_flush(impl->display);
}

static void on_surface_parent(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_parent)) return;
    xwm_surface_parent sp;
    memcpy(&sp, payload.data(), sizeof(sp));
    auto it = impl->surfaces.find(sp.surface_id);
    if (it == impl->surfaces.end()) return;
    ViewerSurface *vs    = it->second;
    const bool     unset = vs->parent_id && !sp.parent_id;
    vs->parent_id        = sp.parent_id;
    if (unset && vs->toplevel && !vs->hidden) xdg_toplevel_set_parent(vs->toplevel, nullptr);
    if (!vs->hidden) vs_apply_parents(impl, vs);
    wl_display_flush(impl->display);
}

static void on_surface_window_menu(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_window_menu)) return;
    xwm_surface_window_menu wm;
    memcpy(&wm, payload.data(), sizeof(wm));
    auto it = impl->surfaces.find(wm.surface_id);
    // With our own latest press, as the real compositor requires
    if (it != impl->surfaces.end() && !it->second->hidden && it->second->toplevel && impl->seat &&
        impl->last_input_serial)
        xdg_toplevel_show_window_menu(it->second->toplevel, impl->seat, impl->last_input_serial,
                                      wm.x, wm.y);
    wl_display_flush(impl->display);
}

static void on_surface_minimize(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_minimize)) return;
    xwm_surface_minimize sm;
    memcpy(&sm, payload.data(), sizeof(sm));
    auto it = impl->surfaces.find(sm.surface_id);
    if (it != impl->surfaces.end() && !it->second->hidden && it->second->toplevel)
        xdg_toplevel_set_minimized(it->second->toplevel);
    wl_display_flush(impl->display);
}

static void on_frame(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_frame)) return;
    xwm_frame fhdr;
    memcpy(&fhdr, payload.data(), sizeof(fhdr));
    if ((fhdr.encoding & XWM_FRAME_BAND) && impl->protocol_version < XWM_FRAME_BANDS_VERSION)
        return;
    if (fhdr.width > MAX_SURFACE_DIMENSION || fhdr.height > MAX_SURFACE_DIMENSION) {
        fprintf(stderr, "xw-view: frame %ux%u exceeds dimension limit, discarding\n", fhdr.width,
                fhdr.height);
        return;
    }
    // Surfaces excluded by --surface: keep nothing for them.
    if (impl->ignored_surfaces.count(fhdr.surface_id)) return;
    // A FRAME before its SURFACE_NEW only shows up as a window if no
    // filter could have excluded it.
    if (!impl->popups.count(fhdr.surface_id) && !impl->pending_surfaces.count(fhdr.surface_id) &&
        !impl->surfaces.count(fhdr.surface_id) &&
        (!impl->filter_ids.empty() || !impl->filter_pattern.empty()))
        return;
    // Apply the update (full frame or damage rects) to this surface's
    // framebuffer; everything below renders from the whole framebuffer.
    xwm_framebuffer      &fb = impl->framebuffers[fhdr.surface_id];
    std::vector<xwm_rect> rects;
    const char           *err = nullptr;
    if (!xwm_apply_frame(fb, payload.data(), payload.size(), &rects, &err)) {
        fprintf(stderr, "xw-view: bad FRAME for surface %u (%s), discarding\n", fhdr.surface_id,
                err);
        if (fb.pixels.empty()) impl->framebuffers.erase(fhdr.surface_id);
        return;
    }
    if (!fb.bands.empty()) return; // wait for the rest of the image
    const uint32_t id = fhdr.surface_id;
    if (auto it = impl->popups.find(id); it != impl->popups.end()) {
        popup_render_frame(impl, it->second, fb.width, fb.height, fb.scale, fb.pixels.data(),
                           &rects);
    } else if (auto tl = impl->surfaces.find(id); tl != impl->surfaces.end()) {
        vs_render_frame(impl, tl->second, fb, rects);
    } else if (!impl->pending_surfaces.count(id)) {
        // FRAME before SURFACE_NEW: the configure will draw this image.
        xwm_surface_new sn{id, fb.width, fb.height, fb.format};
        if (auto *vs = vs_create(impl, sn)) {
            impl->surfaces[id] = vs;
            popup_show_children(impl, id);
        }
    }
}

static void on_surface_responsive(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_responsive)) return;
    xwm_surface_responsive r;
    memcpy(&r, payload.data(), sizeof(r));
    if (r.responsive)
        impl->unresponsive.erase(r.surface_id);
    else
        impl->unresponsive.insert(r.surface_id);
    auto it = impl->surfaces.find(r.surface_id);
    if (it != impl->surfaces.end() && !it->second->hidden) {
        vs_apply_title(impl, it->second);
        wl_display_flush(impl->display);
    }
}

static void on_surface_title(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_title)) return;
    auto *st      = (const xwm_surface_title *)payload.data();
    auto  pend_it = impl->pending_surfaces.find(st->surface_id);
    if (pend_it != impl->pending_surfaces.end()) {
        pend_it->second.title = st->title;
        picker_refresh(impl->picker);
        if (pending_should_show(impl, pend_it->second)) {
            XWM_LOG_DEBUG << "xw-view: promoting surface id=" << st->surface_id << " title='"
                          << st->title << "'\n";
            vs_promote_pending(impl, pend_it->second);
            impl->pending_surfaces.erase(pend_it);
            picker_refresh(impl->picker);
        }
        return;
    }
    auto it = impl->surfaces.find(st->surface_id);
    if (it != impl->surfaces.end()) {
        it->second->title = st->title;
        if (!it->second->hidden) vs_apply_title(impl, it->second);
        wl_display_flush(impl->display);
        picker_refresh(impl->picker);
    }
}

static void on_surface_app_id(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_surface_app_id)) return;
    auto *sa      = (const xwm_surface_app_id *)payload.data();
    auto  pend_it = impl->pending_surfaces.find(sa->surface_id);
    if (pend_it != impl->pending_surfaces.end()) {
        pend_it->second.app_id = sa->app_id;
        picker_refresh(impl->picker);
        if (pending_should_show(impl, pend_it->second)) {
            XWM_LOG_DEBUG << "xw-view: promoting surface id=" << sa->surface_id << " app-id='"
                          << sa->app_id << "'\n";
            vs_promote_pending(impl, pend_it->second);
            impl->pending_surfaces.erase(pend_it);
            picker_refresh(impl->picker);
        }
        return;
    }
    auto it = impl->surfaces.find(sa->surface_id);
    if (it != impl->surfaces.end()) {
        it->second->app_id = sa->app_id;
        if (!it->second->hidden && it->second->toplevel)
            xdg_toplevel_set_app_id(it->second->toplevel, sa->app_id);
        wl_display_flush(impl->display);
        picker_refresh(impl->picker);
    }
}

static void on_cursor(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_cursor)) return;
    auto *chdr = (const xwm_cursor *)payload.data();
    if (chdr->width > 0 && chdr->height > 0) {
        size_t expected_px = (size_t)chdr->width * chdr->height * 4;
        if (payload.size() < sizeof(xwm_cursor) + expected_px) {
            fprintf(stderr, "xw-view: CURSOR payload too short (%zu < %zu), discarding\n",
                    payload.size(), sizeof(xwm_cursor) + expected_px);
            return;
        }
    }
    const uint8_t *pixels = payload.data() + sizeof(xwm_cursor);
    vs_update_cursor(impl, *chdr, pixels);
}

static void on_cursor_shape(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    xwm_cursor_shape cs;
    if (payload.size() < sizeof(cs)) return;
    memcpy(&cs, payload.data(), sizeof(cs));
    vs_set_cursor_shape(impl, cs.shape);
    wl_display_flush(impl->display);
}

static void on_dnd_start(ViewerDisplayImpl *impl, const std::vector<uint8_t> &payload)
{
    if (payload.size() < sizeof(xwm_dnd_start_hdr)) return;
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
    XWM_LOG_DEBUG << "xw-view: DnD start (" << mimes.size() << " MIME types)\n";
    vs_start_dnd(impl, mimes, dhdr->actions);
}

void display_apply_message(ViewerDisplayImpl *impl, const xwm_msg_header &hdr,
                           std::vector<uint8_t> &payload)
{
    switch ((xwm_msg_type)hdr.msg_type) {
    case XWM_MSG_HELLO: {
        xwm_hello h{};
        if (payload.size() >= sizeof(h)) memcpy(&h, payload.data(), sizeof(h));
        uint32_t agreed = xwm_agree_version(XWM_PROTOCOL_MIN_VERSION, XWM_PROTOCOL_VERSION,
                                            h.min_version, h.version);
        if (payload.size() < sizeof(xwm_hello) || !agreed) {
            fprintf(stderr, "xw-view: the server speaks protocol %u..%u, we speak %u..%u\n",
                    h.min_version, h.version, XWM_PROTOCOL_MIN_VERSION, XWM_PROTOCOL_VERSION);
            g_main_loop_quit(impl->main_loop);
            return;
        }
        h.session_name[sizeof(h.session_name) - 1] = '\0';
        impl->protocol_version                     = agreed;
        impl->sends.set_version(agreed);
        XWM_LOG_INFO << "xw-view: connected to session '" << h.session_name << "' (protocol "
                     << agreed << ")\n";
        display_report_features(impl);
        break;
    }
    case XWM_MSG_SEL_DATA:
    case XWM_MSG_PSEL_DATA:
    case XWM_MSG_DND_DATA:
        impl->sends.deliver((xwm_msg_type)hdr.msg_type, payload);
        break;

    // --- Clipboard: incoming (real compositor clipboard → app) ---
    case XWM_MSG_SEL_FETCH:
        handle_fetch(impl, XWM_MSG_SEL_FETCHED, payload);
        break;
    case XWM_MSG_PSEL_FETCH:
        handle_fetch(impl, XWM_MSG_PSEL_FETCHED, payload);
        break;

    case XWM_MSG_SURFACE_NEW:
        on_surface_new(impl, payload);
        break;
    case XWM_MSG_SURFACE_DEL:
        on_surface_del(impl, payload);
        break;
    case XWM_MSG_SURFACE_INPUT_REGION:
        on_surface_input_region(impl, payload);
        break;
    case XWM_MSG_POPUP_ABANDON:
        on_popup_abandon(impl, payload);
        break;
    case XWM_MSG_POPUP_PLACE:
        on_popup_place(impl, payload);
        break;
    case XWM_MSG_SURFACE_STACK:
        popup_set_stack(impl, payload);
        break;
    case XWM_MSG_SURFACE_GEOMETRY:
        on_surface_geometry(impl, payload);
        break;
    case XWM_MSG_SURFACE_SIZE_LIMITS:
        on_surface_size_limits(impl, payload);
        break;
    case XWM_MSG_SURFACE_VIEWPORT:
        on_surface_viewport(impl, payload);
        break;
    case XWM_MSG_POPUP_POSITION:
        on_popup_position(impl, payload);
        break;
    case XWM_MSG_SURFACE_MOVE:
        on_surface_move(impl, payload);
        break;
    case XWM_MSG_SURFACE_RESIZE:
        on_surface_resize(impl, payload);
        break;
    case XWM_MSG_SURFACE_MAXIMIZE:
        on_surface_maximize(impl, payload);
        break;
    case XWM_MSG_SURFACE_UNMAXIMIZE:
        on_surface_unmaximize(impl, payload);
        break;
    case XWM_MSG_SURFACE_FULLSCREEN:
        on_surface_fullscreen(impl, payload);
        break;
    case XWM_MSG_SURFACE_DECORATION:
        on_surface_decoration(impl, payload);
        break;
    case XWM_MSG_SURFACE_PARENT:
        on_surface_parent(impl, payload);
        break;
    case XWM_MSG_SURFACE_WINDOW_MENU:
        on_surface_window_menu(impl, payload);
        break;
    case XWM_MSG_SURFACE_MINIMIZE:
        on_surface_minimize(impl, payload);
        break;
    case XWM_MSG_FRAME:
        on_frame(impl, payload);
        break;
    case XWM_MSG_SURFACE_RESPONSIVE:
        on_surface_responsive(impl, payload);
        break;
    case XWM_MSG_SURFACE_TITLE:
        on_surface_title(impl, payload);
        break;
    case XWM_MSG_SURFACE_APP_ID:
        on_surface_app_id(impl, payload);
        break;
    case XWM_MSG_CURSOR:
        on_cursor(impl, payload);
        break;
    case XWM_MSG_CURSOR_SHAPE:
        on_cursor_shape(impl, payload);
        break;

    // --- Clipboard: outgoing (app clipboard → real compositor) ---
    case XWM_MSG_SEL_OFFER: {
        auto mimes = parse_mimes(payload.data(), payload.size());
        XWM_LOG_DEBUG << "xw-view: incoming selection offer (" << mimes.size() << " MIME types)\n";
        vs_set_selection(impl, mimes);
        break;
    }
    case XWM_MSG_SEL_CLEAR: {
        if (impl->sel_source) {
            wl_data_source_destroy(impl->sel_source);
            impl->sel_source = nullptr;
            impl->sends.cancel(XWM_MSG_SEL_DATA);
        }
        if (impl->data_device) wl_data_device_set_selection(impl->data_device, nullptr, 0);
        wl_display_flush(impl->display);
        break;
    }
    // --- DnD: app → real compositor ---
    case XWM_MSG_DND_START:
        on_dnd_start(impl, payload);
        break;
    case XWM_MSG_DND_CANCEL: {
        if (impl->dnd_source) {
            wl_data_source_destroy(impl->dnd_source);
            impl->dnd_source = nullptr;
            impl->sends.cancel(XWM_MSG_DND_DATA);
        }
        break;
    }

    default:
        primary_selection_handle(impl, hdr.msg_type, payload);
        break;
    }
}

// Fires when data arrives from the xw-server socket
gboolean on_server_fd(gint, GIOCondition, gpointer user_data)
{
    auto *impl = static_cast<ViewerDisplayImpl *>(user_data);

    // Read what is available without blocking (bounded per wakeup so a large
    // frame arriving slowly doesn't freeze the UI), then dispatch every
    // complete message.  Partial messages stay buffered for the next wakeup.
    bool alive = impl->conn->read_available((size_t)8 * 1024 * 1024);

    // Reject oversized payloads before buffering — prevents OOM from malformed messages
    xwm_msg_header       hdr;
    std::vector<uint8_t> payload;
    int                  r;
    while ((r = impl->conn->next_message(&hdr, &payload, XWM_MAX_VIEWER_PAYLOAD)) > 0) {
        display_apply_message(impl, hdr, payload);
        if (!g_main_loop_is_running(impl->main_loop)) return G_SOURCE_CONTINUE;
    }
    if (r < 0) {
        fprintf(stderr, "xw-view: payload %u exceeds limit, disconnecting\n", hdr.payload_length);
        g_main_loop_quit(impl->main_loop);
    } else if (!alive) {
        fprintf(stderr, "xw-view: server disconnected\n");
        g_main_loop_quit(impl->main_loop);
    }
    // picker_run removes both read watches when the loop exits.
    return G_SOURCE_CONTINUE;
}
