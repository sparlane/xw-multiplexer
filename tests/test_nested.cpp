/*
 * test_nested: xw-view end to end, with a second xw-server as its "real"
 * compositor.
 *
 *   app ──Wayland──▶ inner xw-server ──XWM──▶ xw-view ──Wayland──▶ outer xw-server ──XWM──▶ test
 *
 * The test is the app (on the inner server) and the outer server's only
 * viewer, so it sees what xw-view shows and types/clicks into xw-view's
 * windows the way a real compositor would deliver input:
 *
 *  1. The app's window reaches the outer viewer with its title and pixels;
 *     a damaged rect update converges on the new image, and so does a
 *     burst of updates faster than xw-view's buffers are released.
 *     Sub-surfaces restacked by the app (place_below the parent) are
 *     restacked by xw-view in the outer server.  A window with its title
 *     bar in a sub-surface above it (window geometry with a negative y, as
 *     foot draws it) gets that geometry outside: xw-view sets it, and the
 *     app's minimum size likewise.
 *  2. A key typed into the outer window reaches the app.
 *  3. Pointer enter at a position, and a click, reach the app there.
 *  4. A scroll frame reaches the app as one frame (source, value120, axis).
 *  5. A cursor shape the app sets (wp_cursor_shape_v1) is set on xw-view's
 *     pointer in the outer server.
 *  6. Clipboard app → outside: the app's selection is offered to the outer
 *     viewer, and fetching it returns the app's data through both servers.
 *  7. Clipboard outside → app: a selection set by the outer viewer is
 *     offered to the app, and receiving it returns the viewer's data.
 *     The primary selection does the same, both ways.
 *  7c. A window with a wp_viewport (a 64x48 buffer shown at 32x24, cropped
 *     to its window geometry) is shown by xw-view with the outer server's
 *     wp_viewport, and a pointer enter reaches the app in its coordinates.
 *  7e. Window state requests (maximize, fullscreen, minimize) reach the
 *     outer viewer as xw-view's own requests, and the configure the outer
 *     viewer answers with reaches the app.  A dialog's parent is set on
 *     xw-view's windows outside, and the window menu asked for after a
 *     click reaches the outer viewer.
 *  7f. Decorations: the outer viewer can draw them (VIEWER_FEATURES), so
 *     xw-view reports it can and the app is told server_side; xw-view asks
 *     the outer server for server side on its window.  When the outer
 *     viewer stops granting them, xw-view's real decoration is refused,
 *     it reports so, and the app is told client_side.
 *  8. With --real-popups, a grabbing popup is placed by the outer server
 *     (as xw-view's real compositor) and configured in the app at the
 *     position the outer viewer shows it; a click outside dismisses it.
 *     On a window with its title bar above it (geometry y = -10), a popup
 *     whose own geometry reaches 2 px outside its buffer is shown outside
 *     where the app was told it is: xw-view gives the outer server the
 *     anchor and gets the answer relative to its window's real geometry,
 *     and sets the popup's geometry on its real popup.  Its positioner's
 *     parent size and parent configure reach the outer server (its
 *     POPUP_PLACE to the outer viewer has them).
 *  9. xw-view exits 0 on SIGTERM.
 *
 * Usage: WAYLAND_DISPLAY=<inner> test_nested <inner-viewer-socket>
 *            <outer-display-name> <outer-viewer-socket> <xw-view>
 */
#define TEST_NAME "test_nested"
#include "harness.hpp"
#include "../common/frame_codec.hpp"
#include "../cursor-shape-v1-client.h"
#include "../primary-selection-unstable-v1-client.h"
#include "../viewporter-client.h"
#include "../fractional-scale-v1-client.h"
#include "../xdg-decoration-unstable-v1-client.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>

#include <map>
#include <string>

static const char *inner_vsock, *outer_display, *outer_vsock, *viewer_bin;
static const char *APP_TITLE = "nested-app";
static const int   W = 64, H = 48;

// ---------------------------------------------------------------------------
// xw-view
// ---------------------------------------------------------------------------
static pid_t spawn_viewer(bool real_popups)
{
    pid_t pid = fork();
    if (pid != 0) return pid;
    setenv("WAYLAND_DISPLAY", outer_display, 1);
    setenv("GSK_RENDERER", "cairo", 1); // the outer server has no GL
    setenv("GTK_A11Y", "none", 1);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0 && !getenv("NESTED_VERBOSE")) dup2(devnull, STDOUT_FILENO);
    if (real_popups)
        execl(viewer_bin, viewer_bin, "--server", inner_vsock, "--real-popups", (char *)nullptr);
    else
        execl(viewer_bin, viewer_bin, "--server", inner_vsock, (char *)nullptr);
    _exit(127);
}

static bool stop_viewer(pid_t pid)
{
    kill(pid, SIGTERM);
    int  status = 0;
    long until  = now_ms() + 5000;
    while (waitpid(pid, &status, WNOHANG) == 0) {
        if (now_ms() > until) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            return false;
        }
        usleep(20000);
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// ---------------------------------------------------------------------------
// The app's input and clipboard
// ---------------------------------------------------------------------------
struct AppInput {
    std::vector<std::string> ev;
    uint32_t                 key_serial   = 0;
    uint32_t                 press_serial = 0;
    wl_data_offer           *offer        = nullptr; // the current selection
    std::vector<std::string> offer_mimes;
    std::vector<std::string> pending_mimes;
};
static AppInput in;

static std::string fx(wl_fixed_t v) { return std::to_string(wl_fixed_to_int(v)); }

static void kb_keymap(void *, wl_keyboard *, uint32_t, int fd, uint32_t) { close(fd); }
static void kb_enter(void *, wl_keyboard *, uint32_t, wl_surface *, wl_array *) {}
static void kb_leave(void *, wl_keyboard *, uint32_t, wl_surface *) {}
static void kb_key(void *, wl_keyboard *, uint32_t serial, uint32_t, uint32_t key, uint32_t st)
{
    if (st == WL_KEYBOARD_KEY_STATE_PRESSED) in.key_serial = serial;
    in.ev.push_back("key " + std::to_string(key) + " " + std::to_string(st));
}
static void kb_mods(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
static void kb_repeat(void *, wl_keyboard *, int32_t, int32_t) {}
static const wl_keyboard_listener kb_listener = {kb_keymap, kb_enter, kb_leave,
                                                 kb_key,    kb_mods,  kb_repeat};

static uint32_t ptr_enter_serial = 0;
static void p_enter(void *, wl_pointer *, uint32_t serial, wl_surface *, wl_fixed_t x, wl_fixed_t y)
{
    ptr_enter_serial = serial;
    in.ev.push_back("enter " + fx(x) + " " + fx(y));
}
static void p_leave(void *, wl_pointer *, uint32_t, wl_surface *) { in.ev.emplace_back("leave"); }
static void p_motion(void *, wl_pointer *, uint32_t, wl_fixed_t x, wl_fixed_t y)
{
    in.ev.push_back("motion " + fx(x) + " " + fx(y));
}
static void p_button(void *, wl_pointer *, uint32_t serial, uint32_t, uint32_t b, uint32_t st)
{
    if (st == WL_POINTER_BUTTON_STATE_PRESSED) in.press_serial = serial;
    in.ev.push_back("button " + std::to_string(b) + " " + std::to_string(st));
}
static void p_axis(void *, wl_pointer *, uint32_t, uint32_t axis, wl_fixed_t v)
{
    in.ev.push_back("axis " + std::to_string(axis) + " " + fx(v));
}
static void p_frame(void *, wl_pointer *) { in.ev.emplace_back("frame"); }
static void p_source(void *, wl_pointer *, uint32_t s)
{
    in.ev.push_back("source " + std::to_string(s));
}
static void p_stop(void *, wl_pointer *, uint32_t, uint32_t axis)
{
    in.ev.push_back("stop " + std::to_string(axis));
}
static void p_discrete(void *, wl_pointer *, uint32_t axis, int32_t n)
{
    in.ev.push_back("discrete " + std::to_string(axis) + " " + std::to_string(n));
}
static void p_v120(void *, wl_pointer *, uint32_t axis, int32_t n)
{
    in.ev.push_back("v120 " + std::to_string(axis) + " " + std::to_string(n));
}
static const wl_pointer_listener ptr_listener = {p_enter,    p_leave, p_motion, p_button,
                                                 p_axis,     p_frame, p_source, p_stop,
                                                 p_discrete, p_v120,  nullptr};

static void offer_mime(void *, wl_data_offer *, const char *mime)
{
    in.pending_mimes.emplace_back(mime);
}
static void                         offer_actions(void *, wl_data_offer *, uint32_t) {}
static void                         offer_action(void *, wl_data_offer *, uint32_t) {}
static const wl_data_offer_listener offer_listener = {offer_mime, offer_actions, offer_action};

static void dd_offer(void *, wl_data_device *, wl_data_offer *o)
{
    in.pending_mimes.clear();
    wl_data_offer_add_listener(o, &offer_listener, nullptr);
}
static void dd_enter(void *, wl_data_device *, uint32_t, wl_surface *, wl_fixed_t, wl_fixed_t,
                     wl_data_offer *)
{
}
static void dd_leave(void *, wl_data_device *) {}
static void dd_motion(void *, wl_data_device *, uint32_t, wl_fixed_t, wl_fixed_t) {}
static void dd_drop(void *, wl_data_device *) {}
static void dd_selection(void *, wl_data_device *, wl_data_offer *o)
{
    if (in.offer && in.offer != o) wl_data_offer_destroy(in.offer);
    in.offer       = o;
    in.offer_mimes = o ? in.pending_mimes : std::vector<std::string>{};
}
static const wl_data_device_listener dd_listener = {dd_offer,  dd_enter, dd_leave,
                                                    dd_motion, dd_drop,  dd_selection};

static const char APP_CLIP[] = "clipboard text from the app";
static void       src_target(void *, wl_data_source *, const char *) {}
static void       src_send(void *, wl_data_source *, const char *, int32_t fd)
{
    if (write(fd, APP_CLIP, strlen(APP_CLIP)) < 0) perror("write");
    close(fd);
}
static void src_cancelled(void *, wl_data_source *s) { wl_data_source_destroy(s); }
static const wl_data_source_listener src_listener = {src_target, src_send, src_cancelled,
                                                     nullptr,    nullptr,  nullptr};

// ---------------------------------------------------------------------------
// The outer viewer: what xw-view shows
// ---------------------------------------------------------------------------
struct Outer {
    Viewer                                      v;
    std::map<uint32_t, std::string>             titles;
    std::map<uint32_t, xwm_surface_new>         surfaces;
    std::map<uint32_t, xwm_framebuffer>         fbs;
    std::vector<std::string>                    sel_mimes; // last SEL_OFFER
    bool                                        sel_data_seen = false;
    std::string                                 sel_data;
    std::vector<std::string>                    fetches;          // SEL_FETCH mimes
    uint32_t                                    cursor_shape = 0; // last CURSOR_SHAPE
    std::vector<std::string>                    psel_mimes;       // last PSEL_OFFER
    bool                                        psel_data_seen = false;
    std::string                                 psel_data;
    std::vector<std::string>                    psel_fetches; // PSEL_FETCH mimes
    std::map<uint32_t, std::vector<uint32_t>>   stacks;       // SURFACE_STACK by parent
    std::map<uint32_t, xwm_surface_viewport>    viewports;
    std::map<uint32_t, xwm_surface_geometry>    geometries;
    std::map<uint32_t, xwm_surface_size_limits> limits;
    // SURFACE_MAXIMIZE (1) / UNMAXIMIZE (0) / FULLSCREEN (2 + on) /
    // MINIMIZE (4) requests, by surface
    std::map<uint32_t, std::vector<uint32_t>> wm_requests;
    std::map<uint32_t, uint32_t>              decorations;  // SURFACE_DECORATION modes
    std::map<uint32_t, uint32_t>              parents;      // SURFACE_PARENT
    std::vector<xwm_surface_window_menu>      menus;        // SURFACE_WINDOW_MENU
    xwm_popup_place                           last_place{}; // the last POPUP_PLACE
    xwm_popup_place_parent                    last_place_parent{};
};
static Outer out;
static App   app;

static std::vector<std::string> parse_mimes(const Msg &m)
{
    std::vector<std::string> mimes;
    if (m.data.size() < 4) return mimes;
    uint32_t n;
    memcpy(&n, m.data.data(), 4);
    size_t pos = 4;
    while (mimes.size() < n && pos < m.data.size()) {
        std::string s((const char *)m.data.data() + pos,
                      strnlen((const char *)m.data.data() + pos, m.data.size() - pos));
        pos += s.size() + 1;
        mimes.push_back(s);
    }
    return mimes;
}

static void handle(const Msg &m)
{
    switch (m.type) {
    case XWM_MSG_SURFACE_NEW: {
        auto s                     = payload<xwm_surface_new>(m);
        out.surfaces[s.surface_id] = s;
        break;
    }
    case XWM_MSG_SURFACE_DEL: {
        auto id = payload<xwm_surface_del>(m).surface_id;
        out.surfaces.erase(id);
        out.titles.erase(id);
        out.fbs.erase(id);
        break;
    }
    case XWM_MSG_SURFACE_TITLE: {
        auto t                       = payload<xwm_surface_title>(m);
        t.title[sizeof(t.title) - 1] = 0;
        out.titles[t.surface_id]     = t.title;
        break;
    }
    case XWM_MSG_FRAME: {
        if (m.data.size() < sizeof(xwm_frame)) break;
        auto        fr  = payload<xwm_frame>(m);
        const char *err = nullptr;
        if (!xwm_apply_frame(out.fbs[fr.surface_id], m.data.data(), m.data.size(), nullptr, &err))
            fprintf(stderr, TEST_NAME ": bad FRAME for %u: %s\n", fr.surface_id, err);
        break;
    }
    case XWM_MSG_SEL_OFFER:
        out.sel_mimes = parse_mimes(m);
        break;
    case XWM_MSG_PSEL_OFFER:
        out.psel_mimes = parse_mimes(m);
        break;
    case XWM_MSG_PSEL_DATA: {
        auto h             = payload<xwm_sel_data_hdr>(m);
        out.psel_data_seen = true;
        if (m.data.size() >= sizeof(h) + h.nbytes)
            out.psel_data.assign((const char *)m.data.data() + sizeof(h), h.nbytes);
        break;
    }
    case XWM_MSG_PSEL_FETCH: {
        auto r                     = payload<xwm_sel_req>(m);
        r.mime[sizeof(r.mime) - 1] = 0;
        out.psel_fetches.emplace_back(r.mime);
        break;
    }
    case XWM_MSG_SEL_DATA: {
        auto h            = payload<xwm_sel_data_hdr>(m);
        out.sel_data_seen = true;
        if (m.data.size() >= sizeof(h) + h.nbytes)
            out.sel_data.assign((const char *)m.data.data() + sizeof(h), h.nbytes);
        break;
    }
    case XWM_MSG_SEL_FETCH: {
        auto r                     = payload<xwm_sel_req>(m);
        r.mime[sizeof(r.mime) - 1] = 0;
        out.fetches.emplace_back(r.mime);
        break;
    }
    case XWM_MSG_SURFACE_VIEWPORT: {
        auto v                      = payload<xwm_surface_viewport>(m);
        out.viewports[v.surface_id] = v;
        break;
    }
    case XWM_MSG_SURFACE_GEOMETRY: {
        auto g                       = payload<xwm_surface_geometry>(m);
        out.geometries[g.surface_id] = g;
        break;
    }
    case XWM_MSG_SURFACE_SIZE_LIMITS: {
        auto l                   = payload<xwm_surface_size_limits>(m);
        out.limits[l.surface_id] = l;
        break;
    }
    case XWM_MSG_SURFACE_STACK: {
        auto h = payload<xwm_surface_stack>(m);
        if (m.data.size() < sizeof(h) + (size_t)h.count * 4) break;
        auto &ids = out.stacks[h.parent_id];
        ids.assign(h.count, 0);
        if (h.count) memcpy(ids.data(), m.data.data() + sizeof(h), (size_t)h.count * 4);
        break;
    }
    case XWM_MSG_SURFACE_MAXIMIZE:
        out.wm_requests[payload<xwm_surface_maximize>(m).surface_id].push_back(1);
        break;
    case XWM_MSG_SURFACE_UNMAXIMIZE:
        out.wm_requests[payload<xwm_surface_unmaximize>(m).surface_id].push_back(0);
        break;
    case XWM_MSG_SURFACE_FULLSCREEN: {
        auto f = payload<xwm_surface_fullscreen>(m);
        out.wm_requests[f.surface_id].push_back(2 + (f.fullscreen ? 1 : 0));
        break;
    }
    case XWM_MSG_SURFACE_PARENT: {
        auto sp                    = payload<xwm_surface_parent>(m);
        out.parents[sp.surface_id] = sp.parent_id;
        break;
    }
    case XWM_MSG_SURFACE_WINDOW_MENU:
        out.menus.push_back(payload<xwm_surface_window_menu>(m));
        break;
    case XWM_MSG_SURFACE_DECORATION: {
        auto d                        = payload<xwm_surface_decoration>(m);
        out.decorations[d.surface_id] = d.mode;
        break;
    }
    case XWM_MSG_SURFACE_MINIMIZE:
        out.wm_requests[payload<xwm_surface_minimize>(m).surface_id].push_back(4);
        break;
    case XWM_MSG_CURSOR_SHAPE:
        out.cursor_shape = payload<xwm_cursor_shape>(m).shape;
        break;
    case XWM_MSG_POPUP_PLACE: {
        // The test is the outer server's primary viewer: let the outer
        // server place xw-view's popups itself, as a real compositor would.
        auto p                = payload<xwm_popup_place>(m);
        out.last_place        = p;
        out.last_place_parent = {};
        if (m.data.size() >= sizeof(p) + sizeof(xwm_popup_place_parent))
            memcpy(&out.last_place_parent, m.data.data() + sizeof(p),
                   sizeof(out.last_place_parent));
        xwm_popup_placed a{};
        a.surface_id = p.surface_id;
        a.token      = p.token;
        a.status     = XWM_POPUP_PLACED_DECLINED;
        viewer_send(&out.v, XWM_MSG_POPUP_PLACED, &a, sizeof(a));
        break;
    }
    default:
        break;
    }
}

static wp_cursor_shape_manager_v1              *shape_mgr = nullptr;
static zwp_primary_selection_device_manager_v1 *psel_mgr  = nullptr;
static wp_viewporter                           *vporter   = nullptr;
static wp_fractional_scale_manager_v1          *frac_mgr  = nullptr;
static zxdg_decoration_manager_v1              *deco_mgr  = nullptr;
static void reg_global(void *, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name))
        shape_mgr = (wp_cursor_shape_manager_v1 *)wl_registry_bind(
            r, name, &wp_cursor_shape_manager_v1_interface, 1);
    else if (!strcmp(iface, wp_viewporter_interface.name))
        vporter = (wp_viewporter *)wl_registry_bind(r, name, &wp_viewporter_interface, 1);
    else if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name))
        deco_mgr = (zxdg_decoration_manager_v1 *)wl_registry_bind(
            r, name, &zxdg_decoration_manager_v1_interface, 1);
    else if (!strcmp(iface, wp_fractional_scale_manager_v1_interface.name))
        frac_mgr = (wp_fractional_scale_manager_v1 *)wl_registry_bind(
            r, name, &wp_fractional_scale_manager_v1_interface, 1);
    else if (!strcmp(iface, zwp_primary_selection_device_manager_v1_interface.name))
        psel_mgr = (zwp_primary_selection_device_manager_v1 *)wl_registry_bind(
            r, name, &zwp_primary_selection_device_manager_v1_interface, 1);
}

// The app's primary selection: what it is offered, and what it offers.
static zwp_primary_selection_offer_v1 *psel_offer = nullptr;
static std::vector<std::string>        psel_pending_mimes, psel_offer_mimes;
static void psel_offer_mime(void *, zwp_primary_selection_offer_v1 *, const char *mime)
{
    psel_pending_mimes.emplace_back(mime);
}
static const zwp_primary_selection_offer_v1_listener psel_offer_listener = {psel_offer_mime};
static void psel_data_offer(void *, zwp_primary_selection_device_v1 *,
                            zwp_primary_selection_offer_v1 *o)
{
    psel_pending_mimes.clear();
    zwp_primary_selection_offer_v1_add_listener(o, &psel_offer_listener, nullptr);
}
static void psel_selection(void *, zwp_primary_selection_device_v1 *,
                           zwp_primary_selection_offer_v1 *o)
{
    if (psel_offer && psel_offer != o) zwp_primary_selection_offer_v1_destroy(psel_offer);
    psel_offer       = o;
    psel_offer_mimes = o ? psel_pending_mimes : std::vector<std::string>{};
}
static const zwp_primary_selection_device_v1_listener psel_dev_listener = {psel_data_offer,
                                                                           psel_selection};
static const char APP_PRIMARY[] = "primary selection from the app";
static void       psel_send(void *, zwp_primary_selection_source_v1 *, const char *, int32_t fd)
{
    if (write(fd, APP_PRIMARY, strlen(APP_PRIMARY)) < 0) perror("write");
    close(fd);
}
static void psel_cancelled(void *, zwp_primary_selection_source_v1 *s)
{
    zwp_primary_selection_source_v1_destroy(s);
}
static const zwp_primary_selection_source_v1_listener psel_src_listener = {psel_send,
                                                                           psel_cancelled};

static bool pump_until(const std::function<bool()> &pred, int timeout_ms);

// Receive the app's offer of `mime` into a pipe, answering the outer
// viewer's first fetch (in `fetches`) with `data` as `reply`; what the app read.
static std::string receive_through_outer(const std::function<void(int)> &receive,
                                         std::vector<std::string> &fetches, uint32_t reply,
                                         const char *data, bool *answered)
{
    int fds[2];
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) < 0) return "<pipe>";
    receive(fds[1]);
    close(fds[1]);
    wl_display_flush(app.dpy);
    bool        eof = false;
    std::string got;
    *answered = false;
    pump_until(
        [&] {
            if (!*answered && !fetches.empty()) {
                std::vector<uint8_t> d(sizeof(xwm_sel_data_hdr) + strlen(data));
                xwm_sel_data_hdr     h{};
                snprintf(h.mime, sizeof(h.mime), "%s", fetches.front().c_str());
                h.nbytes = (uint32_t)strlen(data);
                memcpy(d.data(), &h, sizeof(h));
                memcpy(d.data() + sizeof(h), data, h.nbytes);
                viewer_send(&out.v, reply, d.data(), (uint32_t)d.size());
                *answered = true;
            }
            char    buf[256];
            ssize_t r;
            while ((r = read(fds[0], buf, sizeof(buf))) > 0) got.append(buf, (size_t)r);
            if (r == 0) eof = true;
            return eof;
        },
        5000);
    close(fds[0]);
    return eof ? got : got + " (no EOF)";
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

// Handle the outer viewer's messages and the app's events until pred holds.
static bool pump_until(const std::function<bool()> &pred, int timeout_ms)
{
    long deadline = now_ms() + timeout_ms;
    for (;;) {
        if (pred()) return true;
        long left = deadline - now_ms();
        if (left <= 0) return false;
        Msg m;
        if (viewer_next(&out.v, &app, &m, (int)std::min(left, 50L))) handle(m);
    }
}

static uint32_t window_id(const char *title)
{
    for (const auto &[id, t] : out.titles)
        if (t.find(title) != std::string::npos && out.surfaces.count(id)) return id;
    return 0;
}

// A W x H ARGB8888 buffer holding the image `px` (a gradient to begin with)
// with `rect` filled with `color`: only `rect` differs from the last one.
static wl_buffer *pattern_buffer(std::vector<uint32_t> &px, const xwm_rect &rect, uint32_t color)
{
    if (px.size() != (size_t)W * H) {
        px.assign((size_t)W * H, 0);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                px[(size_t)y * W + x] =
                    0xff000000u | (uint32_t)(x * 4) << 16 | (uint32_t)(y * 5) << 8 | 0x40;
    }
    for (uint32_t y = rect.y; y < rect.y + rect.h; ++y)
        for (uint32_t x = rect.x; x < rect.x + rect.w; ++x) px[(size_t)y * W + x] = color;
    int   size = W * H * 4;
    int   fd   = memfd_create("buf", MFD_CLOEXEC);
    void *map  = MAP_FAILED;
    if (fd >= 0 && ftruncate(fd, size) == 0)
        map = mmap(nullptr, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) return nullptr;
    memcpy(map, px.data(), (size_t)size);
    munmap(map, (size_t)size);
    wl_shm_pool *pool = wl_shm_create_pool(app.shm, fd, size);
    wl_buffer   *b    = wl_shm_pool_create_buffer(pool, 0, W, H, W * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return b;
}

static bool shows(uint32_t id, const std::vector<uint32_t> &px)
{
    auto it = out.fbs.find(id);
    if (it == out.fbs.end() || it->second.width != (uint32_t)W ||
        it->second.height != (uint32_t)H || it->second.pixels.size() != px.size() * 4)
        return false;
    const auto *got = (const uint32_t *)it->second.pixels.data();
    for (size_t i = 0; i < px.size(); ++i)
        if ((got[i] & 0xffffff) != (px[i] & 0xffffff)) return false;
    return true;
}

static std::string joined(const std::vector<std::string> &v)
{
    std::string s;
    for (const auto &e : v) s += (s.empty() ? "" : ", ") + e;
    return s;
}
static bool has_event(const std::string &e)
{
    return std::find(in.ev.begin(), in.ev.end(), e) != in.ev.end();
}

static void send_ptr(uint32_t surface, uint32_t type, int x, int y, uint32_t button = 0,
                     uint32_t state = 0)
{
    xwm_input_ptr p{};
    p.surface_id   = surface;
    p.event_type   = type;
    p.x            = wl_fixed_from_int(x);
    p.y            = wl_fixed_from_int(y);
    p.button       = button;
    p.button_state = state;
    viewer_send(&out.v, XWM_MSG_INPUT_PTR, &p, sizeof(p));
}

static void click(uint32_t surface, int x, int y)
{
    send_ptr(surface, XWM_PTR_MOTION, x, y);
    send_ptr(surface, XWM_PTR_BUTTON, x, y, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
    send_ptr(surface, XWM_PTR_BUTTON, x, y, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
}

// ---------------------------------------------------------------------------
// Popup
// ---------------------------------------------------------------------------
struct Popup {
    wl_surface  *surf = nullptr;
    xdg_surface *xs   = nullptr;
    xdg_popup   *pp   = nullptr;
    int          x = -1, y = -1;
    bool         configured = false, done = false;
};
static void pp_configure(void *d, xdg_popup *, int32_t x, int32_t y, int32_t, int32_t)
{
    ((Popup *)d)->x = x;
    ((Popup *)d)->y = y;
}
static void                     pp_done(void *d, xdg_popup *) { ((Popup *)d)->done = true; }
static void                     pp_repositioned(void *, xdg_popup *, uint32_t) {}
static const xdg_popup_listener pp_listener = {pp_configure, pp_done, pp_repositioned};
static void                     pxs_configure(void *d, xdg_surface *xs, uint32_t serial)
{
    xdg_surface_ack_configure(xs, serial);
    ((Popup *)d)->configured = true;
}
static const xdg_surface_listener pxs_listener = {pxs_configure};

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr,
                "usage: %s <inner-viewer-socket> <outer-display> <outer-viewer-socket> "
                "<xw-view>\n",
                argv[0]);
        return 2;
    }
    inner_vsock   = argv[1];
    outer_display = argv[2];
    outer_vsock   = argv[3];
    viewer_bin    = argv[4];
    signal(SIGPIPE, SIG_IGN);

    // Exercise a legacy outer peer while xw-view negotiates IDs with the inner server.
    CHECK(viewer_connect(&out.v, outer_vsock, 25), "outer viewer connect");
    // The "real compositor" draws server-side decorations (7f)
    xwm_viewer_features ssd{XWM_VIEWER_FEATURE_SSD};
    viewer_send(&out.v, XWM_MSG_VIEWER_FEATURES, &ssd, sizeof(ssd));
    app.wm_version = 6; // positioner parent size/configure (v3)
    if (!app_open(&app) || !app.seat || !app.ddm) {
        fprintf(stderr, TEST_NAME ": can't connect the app\n");
        return 1;
    }
    wl_keyboard *kb = wl_seat_get_keyboard(app.seat);
    wl_keyboard_add_listener(kb, &kb_listener, nullptr);
    wl_pointer *ptr = wl_seat_get_pointer(app.seat);
    wl_pointer_add_listener(ptr, &ptr_listener, nullptr);
    wl_data_device *dd = wl_data_device_manager_get_data_device(app.ddm, app.seat);
    wl_data_device_add_listener(dd, &dd_listener, nullptr);

    pid_t viewer = spawn_viewer(false);

    // 1. The window and its pixels
    Toplevel t;
    CHECK(map_toplevel(&app, &t, W, H, APP_TITLE), "toplevel");
    std::vector<uint32_t> px;
    wl_surface_attach(t.surf, pattern_buffer(px, {0, 0, 0, 0}, 0), 0, 0);
    wl_surface_damage(t.surf, 0, 0, W, H);
    wl_surface_commit(t.surf);
    uint32_t win = 0;
    CHECK(pump_until([&] { return (win = window_id(APP_TITLE)) && shows(win, px); }, 10000),
          "the app's window (title %s, its pixels) didn't reach the outer viewer (window %u)",
          APP_TITLE, win);
    if (!win) {
        stop_viewer(viewer);
        return 1;
    }

    const xwm_rect damage{10, 20, 8, 6};
    wl_surface_attach(t.surf, pattern_buffer(px, damage, 0xffff0000), 0, 0);
    wl_surface_damage(t.surf, (int)damage.x, (int)damage.y, (int)damage.w, (int)damage.h);
    wl_surface_commit(t.surf);
    CHECK(pump_until([&] { return shows(win, px); }, 3000), "the damaged update didn't arrive");

    // A burst of small updates, faster than buffers come back: xw-view draws
    // into whichever buffer is free, bringing it up to date, so the outer
    // viewer ends on the last image.
    for (uint32_t i = 0; i < 30; ++i) {
        const xwm_rect r{(uint16_t)((i * 7) % (W - 6)), (uint16_t)((i * 5) % (H - 6)), 6, 6};
        wl_surface_attach(t.surf, pattern_buffer(px, r, 0xff000000u | i * 0x081020u), 0, 0);
        wl_surface_damage(t.surf, (int)r.x, (int)r.y, (int)r.w, (int)r.h);
        wl_surface_commit(t.surf);
        wl_display_flush(app.dpy);
    }
    CHECK(pump_until([&] { return shows(win, px); }, 5000),
          "after a burst of updates the outer viewer doesn't show the last image");

    // Sub-surfaces A (10x10) and B (12x12); A is then put below the window
    {
        wl_surface    *sa  = wl_compositor_create_surface(app.comp);
        wl_surface    *sb  = wl_compositor_create_surface(app.comp);
        wl_subsurface *ssa = wl_subcompositor_get_subsurface(app.sub, sa, t.surf);
        wl_subsurface *ssb = wl_subcompositor_get_subsurface(app.sub, sb, t.surf);
        wl_surface_attach(sa, make_buffer(&app, 10, 10, 0xff0000ff), 0, 0);
        wl_surface_commit(sa);
        wl_surface_attach(sb, make_buffer(&app, 12, 12, 0xff00ff00), 0, 0);
        wl_surface_commit(sb);
        wl_subsurface_place_below(ssa, t.surf);
        wl_surface_commit(t.surf);
        auto child_of_width = [&](uint32_t w) -> uint32_t {
            for (const auto &[id, sn] : out.surfaces)
                if (sn.parent_id == win && out.fbs.count(id) && out.fbs[id].width == w) return id;
            return 0;
        };
        uint32_t a_out = 0, b_out = 0;
        CHECK(pump_until(
                  [&] {
                      a_out = child_of_width(10);
                      b_out = child_of_width(12);
                      return a_out && b_out && out.stacks.count(win) &&
                             out.stacks[win] == std::vector<uint32_t>{a_out, win, b_out};
                  },
                  5000),
              "sub-surfaces not restacked outside (A %u, B %u, %zu entries)", a_out, b_out,
              out.stacks.count(win) ? out.stacks[win].size() : (size_t)0);
        wl_subsurface_destroy(ssa);
        wl_subsurface_destroy(ssb);
        wl_surface_destroy(sa);
        wl_surface_destroy(sb);
        CHECK(pump_until(
                  [&] {
                      for (const auto &[id, sn] : out.surfaces)
                          if (sn.parent_id == win) return false;
                      return true;
                  },
                  3000),
              "the sub-surfaces didn't go away outside");
    }

    // A window whose title bar is a sub-surface above it: its geometry
    // (0,-10) reaches the outer server as xw-view's window geometry
    {
        const char *title = "geometry-window";
        Toplevel    g;
        CHECK(map_toplevel(&app, &g, 40, 30, title), "geometry toplevel");
        wl_surface    *bar  = wl_compositor_create_surface(app.comp);
        wl_subsurface *sbar = wl_subcompositor_get_subsurface(app.sub, bar, g.surf);
        wl_subsurface_set_position(sbar, 0, -10);
        wl_surface_attach(bar, make_buffer(&app, 40, 10, 0xff202020), 0, 0);
        wl_surface_commit(bar);
        xdg_surface_set_window_geometry(g.xs, 0, -10, 40, 40);
        xdg_toplevel_set_min_size(g.tl, 30, 20);
        wl_surface_attach(g.surf, make_buffer(&app, 40, 30, 0xff808080), 0, 0);
        wl_surface_damage(g.surf, 0, 0, 40, 30);
        wl_surface_commit(g.surf);
        uint32_t gw = 0;
        CHECK(pump_until(
                  [&] {
                      gw = window_id(title);
                      if (!gw || !out.geometries.count(gw)) return false;
                      const auto &og = out.geometries[gw];
                      return og.x == 0 && og.y == -10 && og.width == 40 && og.height == 40;
                  },
                  5000),
              "xw-view's window %u: geometry not 0,-10 40x40 outside", gw);
        CHECK(pump_until(
                  [&] {
                      if (!gw || !out.limits.count(gw)) return false;
                      const auto &ol = out.limits[gw];
                      return ol.min_width == 30 && ol.min_height == 20 && ol.max_width == 0 &&
                             ol.max_height == 0;
                  },
                  5000),
              "xw-view's window %u: min size not 30x20 outside", gw);
        wl_subsurface_destroy(sbar);
        wl_surface_destroy(bar);
        xdg_toplevel_destroy(g.tl);
        xdg_surface_destroy(g.xs);
        wl_surface_destroy(g.surf);
        CHECK(pump_until([&] { return !gw || !out.surfaces.count(gw); }, 3000),
              "the geometry window didn't go away outside");
    }

    // 2. Keyboard
    in.ev.clear();
    xwm_input_key key{};
    key.surface_id = win;
    key.key        = 30;
    key.state      = WL_KEYBOARD_KEY_STATE_PRESSED;
    viewer_send(&out.v, XWM_MSG_INPUT_KEY, &key, sizeof(key));
    key.state = WL_KEYBOARD_KEY_STATE_RELEASED;
    viewer_send(&out.v, XWM_MSG_INPUT_KEY, &key, sizeof(key));
    CHECK(pump_until([] { return has_event("key 30 0"); }, 3000),
          "the key didn't reach the app (got [%s])", joined(in.ev).c_str());
    CHECK(has_event("key 30 1"), "no press before the release (got [%s])", joined(in.ev).c_str());

    // 3. Pointer
    in.ev.clear();
    send_ptr(win, XWM_PTR_ENTER, 10, 12);
    click(win, 20, 30);
    CHECK(pump_until([] { return has_event("button 272 0"); }, 3000),
          "the click didn't reach the app (got [%s])", joined(in.ev).c_str());
    CHECK(has_event("enter 10 12") && has_event("motion 20 30") && has_event("button 272 1"),
          "pointer events [%s]", joined(in.ev).c_str());

    // 4. Scroll: one frame, as the real compositor sent it
    in.ev.clear();
    xwm_ptr_scroll s{};
    s.flags       = XWM_SCROLL_HAS_SOURCE | XWM_SCROLL_VALUE | XWM_SCROLL_VALUE120;
    s.source      = WL_POINTER_AXIS_SOURCE_WHEEL;
    s.value[0]    = wl_fixed_from_int(15);
    s.value120[0] = 120;
    {
        uint8_t       buf[sizeof(xwm_input_ptr) + sizeof(xwm_ptr_scroll)];
        xwm_input_ptr p{};
        p.surface_id = win;
        p.event_type = XWM_PTR_SCROLL;
        memcpy(buf, &p, sizeof(p));
        memcpy(buf + sizeof(p), &s, sizeof(s));
        viewer_send(&out.v, XWM_MSG_INPUT_PTR, buf, sizeof(buf));
    }
    CHECK(pump_until([] { return has_event("frame"); }, 3000), "no scroll frame (got [%s])",
          joined(in.ev).c_str());
    const std::string want_scroll = "source 0, v120 0 120, axis 0 15, frame";
    CHECK(joined(in.ev) == want_scroll, "scroll: got [%s], want [%s]", joined(in.ev).c_str(),
          want_scroll.c_str());

    // 5. Cursor shape (the pointer is still in the window)
    {
        wl_registry *reg = wl_display_get_registry(app.dpy);
        wl_registry_add_listener(reg, &reg_listener, nullptr);
        wl_display_roundtrip(app.dpy);
        CHECK(shape_mgr, "no wp_cursor_shape_manager_v1");
        if (shape_mgr) {
            auto *dev = wp_cursor_shape_manager_v1_get_pointer(shape_mgr, ptr);
            wp_cursor_shape_device_v1_set_shape(dev, ptr_enter_serial,
                                                WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
            CHECK(
                pump_until([] { return out.cursor_shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT; },
                           3000),
                "the cursor shape didn't reach the outer server (shape %u)", out.cursor_shape);
            wp_cursor_shape_device_v1_destroy(dev);
        }
    }

    // 6. Clipboard, app → outside
    wl_data_source *src = wl_data_device_manager_create_data_source(app.ddm);
    wl_data_source_add_listener(src, &src_listener, nullptr);
    wl_data_source_offer(src, "text/plain;charset=utf-8");
    wl_data_device_set_selection(dd, src, in.key_serial);
    CHECK(pump_until(
              [] {
                  return std::find(out.sel_mimes.begin(), out.sel_mimes.end(),
                                   "text/plain;charset=utf-8") != out.sel_mimes.end();
              },
              3000),
          "the app's selection wasn't offered outside (mimes [%s])", joined(out.sel_mimes).c_str());
    xwm_sel_req req{};
    snprintf(req.mime, sizeof(req.mime), "text/plain;charset=utf-8");
    viewer_send(&out.v, XWM_MSG_SEL_REQ, &req, sizeof(req));
    CHECK(pump_until([] { return out.sel_data_seen; }, 5000), "no SEL_DATA");
    CHECK(out.sel_data == APP_CLIP, "outside got \"%s\", want \"%s\"", out.sel_data.c_str(),
          APP_CLIP);

    // 7. Clipboard, outside → app
    static const char OUT_CLIP[] = "clipboard text from outside";
    {
        const char           mimes[] = "\0\0\0\0text/plain";
        std::vector<uint8_t> p(mimes, mimes + sizeof(mimes));
        p[0] = 1;
        viewer_send(&out.v, XWM_MSG_SEL_INCOMING, p.data(), (uint32_t)p.size());
    }
    CHECK(pump_until(
              [] {
                  return in.offer && std::find(in.offer_mimes.begin(), in.offer_mimes.end(),
                                               "text/plain") != in.offer_mimes.end();
              },
              3000),
          "the outside selection wasn't offered to the app (mimes [%s])",
          joined(in.offer_mimes).c_str());
    if (in.offer) {
        int fds[2];
        CHECK(pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0, "pipe");
        wl_data_offer_receive(in.offer, "text/plain", fds[1]);
        close(fds[1]);
        wl_display_flush(app.dpy);
        bool        answered = false, eof = false;
        std::string got;
        pump_until(
            [&] {
                if (!answered && !out.fetches.empty()) {
                    std::vector<uint8_t> d(sizeof(xwm_sel_data_hdr) + strlen(OUT_CLIP));
                    xwm_sel_data_hdr     h{};
                    snprintf(h.mime, sizeof(h.mime), "%s", out.fetches.front().c_str());
                    h.nbytes = (uint32_t)strlen(OUT_CLIP);
                    memcpy(d.data(), &h, sizeof(h));
                    memcpy(d.data() + sizeof(h), OUT_CLIP, h.nbytes);
                    viewer_send(&out.v, XWM_MSG_SEL_FETCHED, d.data(), (uint32_t)d.size());
                    answered = true;
                }
                char    buf[256];
                ssize_t r;
                while ((r = read(fds[0], buf, sizeof(buf))) > 0) got.append(buf, (size_t)r);
                if (r == 0) eof = true;
                return eof;
            },
            5000);
        close(fds[0]);
        CHECK(answered, "the outer viewer was never asked for its selection");
        CHECK(eof && got == OUT_CLIP, "the app got \"%s\"%s, want \"%s\"", got.c_str(),
              eof ? "" : " (no EOF)", OUT_CLIP);
    }

    // 7b. Primary selection, both ways
    CHECK(psel_mgr, "no zwp_primary_selection_device_manager_v1");
    if (psel_mgr) {
        auto *pdev = zwp_primary_selection_device_manager_v1_get_device(psel_mgr, app.seat);
        zwp_primary_selection_device_v1_add_listener(pdev, &psel_dev_listener, nullptr);
        auto *psrc = zwp_primary_selection_device_manager_v1_create_source(psel_mgr);
        zwp_primary_selection_source_v1_add_listener(psrc, &psel_src_listener, nullptr);
        zwp_primary_selection_source_v1_offer(psrc, "text/plain");
        zwp_primary_selection_device_v1_set_selection(pdev, psrc, in.key_serial);
        CHECK(pump_until(
                  [] {
                      return std::find(out.psel_mimes.begin(), out.psel_mimes.end(),
                                       "text/plain") != out.psel_mimes.end();
                  },
                  3000),
              "the app's primary selection wasn't offered outside");
        xwm_sel_req preq{};
        snprintf(preq.mime, sizeof(preq.mime), "text/plain");
        viewer_send(&out.v, XWM_MSG_PSEL_REQ, &preq, sizeof(preq));
        CHECK(pump_until([] { return out.psel_data_seen; }, 5000), "no PSEL_DATA");
        CHECK(out.psel_data == APP_PRIMARY, "outside got primary \"%s\"", out.psel_data.c_str());

        static const char    OUT_PRIMARY[] = "primary selection from outside";
        const char           pm[]          = "\0\0\0\0UTF8_STRING";
        std::vector<uint8_t> pp(pm, pm + sizeof(pm));
        pp[0] = 1;
        viewer_send(&out.v, XWM_MSG_PSEL_INCOMING, pp.data(), (uint32_t)pp.size());
        CHECK(pump_until(
                  [] {
                      return psel_offer &&
                             std::find(psel_offer_mimes.begin(), psel_offer_mimes.end(),
                                       "UTF8_STRING") != psel_offer_mimes.end();
                  },
                  3000),
              "the outside primary selection wasn't offered to the app (mimes [%s])",
              joined(psel_offer_mimes).c_str());
        if (psel_offer) {
            bool        answered = false;
            std::string got      = receive_through_outer(
                [](int fd) {
                    zwp_primary_selection_offer_v1_receive(psel_offer, "UTF8_STRING", fd);
                },
                out.psel_fetches, XWM_MSG_PSEL_FETCHED, OUT_PRIMARY, &answered);
            CHECK(answered, "the outer viewer was never asked for its primary selection");
            CHECK(got == OUT_PRIMARY, "the app got primary \"%s\"", got.c_str());
        }
    }

    // 7c. A viewport: 64x48 shown at 32x24, geometry (2,2 28x20)
    CHECK(vporter, "no wp_viewporter");
    if (vporter) {
        Toplevel t2;
        t2.surf = wl_compositor_create_surface(app.comp);
        t2.xs   = xdg_wm_base_get_xdg_surface(app.wm, t2.surf);
        t2.tl   = xdg_surface_get_toplevel(t2.xs);
        xdg_surface_add_listener(t2.xs, &harness_xs_listener, &t2);
        xdg_toplevel_set_title(t2.tl, "nested-viewport");
        wl_surface_commit(t2.surf);
        wl_display_roundtrip(app.dpy);
        wp_viewport *vp = wp_viewporter_get_viewport(vporter, t2.surf);
        wp_viewport_set_destination(vp, 32, 24);
        xdg_surface_set_window_geometry(t2.xs, 2, 2, 28, 20);
        wl_surface_attach(t2.surf, make_buffer(&app, 64, 48, 0xff8040c0), 0, 0);
        wl_surface_commit(t2.surf);
        uint32_t w2 = 0;
        CHECK(pump_until(
                  [&] {
                      w2 = window_id("nested-viewport");
                      if (!w2 || !out.viewports.count(w2) || !out.fbs.count(w2)) return false;
                      const auto &v = out.viewports[w2];
                      return out.fbs[w2].width == 64 && v.dst_w == 28 && v.dst_h == 20 &&
                             v.src_x == wl_fixed_from_int(4) && v.src_y == wl_fixed_from_int(4) &&
                             v.src_w == wl_fixed_from_int(56) && v.src_h == wl_fixed_from_int(40);
                  },
                  5000),
              "the viewport window isn't shown with the outer server's viewport (window %u)", w2);
        if (w2) {
            in.ev.clear();
            send_ptr(w2, XWM_PTR_ENTER, 10, 12);
            CHECK(pump_until([] { return has_event("enter 12 14"); }, 3000),
                  "pointer events on the viewport window [%s] (want enter 12 14)",
                  joined(in.ev).c_str());
        }
        wp_viewport_destroy(vp);
        xdg_toplevel_destroy(t2.tl);
        xdg_surface_destroy(t2.xs);
        wl_surface_destroy(t2.surf);
        CHECK(pump_until([&] { return !out.surfaces.count(w2); }, 3000),
              "the viewport window didn't go away");
    }

    // 7d. A fractional scale outside reaches the app through xw-view
    CHECK(frac_mgr, "no wp_fractional_scale_manager_v1");
    if (frac_mgr) {
        static uint32_t                              app_scale = 0;
        static const wp_fractional_scale_v1_listener fl        = {
            [](void *, wp_fractional_scale_v1 *, uint32_t v) { app_scale = v; }};
        wp_fractional_scale_v1 *fs =
            wp_fractional_scale_manager_v1_get_fractional_scale(frac_mgr, t.surf);
        wp_fractional_scale_v1_add_listener(fs, &fl, nullptr);
        wl_display_roundtrip(app.dpy);
        CHECK(app_scale == 120, "the app's first preferred_scale %u (want 120)", app_scale);
        auto outer_output = [](uint32_t scale120) {
            uint8_t           buf[sizeof(xwm_viewer_output) + sizeof(xwm_viewer_output_fractional)];
            xwm_viewer_output o{};
            o.width          = 1920;
            o.height         = 1080;
            o.refresh_mhz    = 60000;
            o.scale          = 1;
            o.phys_width_mm  = 527;
            o.phys_height_mm = 296;
            xwm_viewer_output_fractional f{scale120};
            memcpy(buf, &o, sizeof(o));
            memcpy(buf + sizeof(o), &f, sizeof(f));
            viewer_send(&out.v, XWM_MSG_VIEWER_OUTPUT, buf, sizeof(buf));
        };
        outer_output(180);
        CHECK(pump_until([] { return app_scale == 180; }, 3000),
              "the app's preferred_scale is %u (want 180)", app_scale);
        outer_output(120);
        CHECK(pump_until([] { return app_scale == 120; }, 3000),
              "the app's preferred_scale is %u after the reset (want 120)", app_scale);
        wp_fractional_scale_v1_destroy(fs);
    }

    // 7e. Window state requests go through xw-view to the outer compositor
    {
        struct Cfg {
            int                   n = 0;
            int32_t               w = 0, h = 0;
            std::vector<uint32_t> states;
        };
        static Cfg                         cfg;
        static const xdg_toplevel_listener tl = {
            [](void *, xdg_toplevel *, int32_t w, int32_t h, wl_array *st) {
                cfg.n++;
                cfg.w = w;
                cfg.h = h;
                cfg.states.assign((const uint32_t *)st->data,
                                  (const uint32_t *)st->data + st->size / sizeof(uint32_t));
            },
            [](void *, xdg_toplevel *) {}, [](void *, xdg_toplevel *, int32_t, int32_t) {},
            [](void *, xdg_toplevel *, wl_array *) {}};
        xdg_toplevel_add_listener(t.tl, &tl, nullptr);
        auto requested = [&](uint32_t r) {
            const auto &v = out.wm_requests[win];
            return std::find(v.begin(), v.end(), r) != v.end();
        };
        auto has_state = [](uint32_t st) {
            return std::find(cfg.states.begin(), cfg.states.end(), st) != cfg.states.end();
        };
        auto outer_configure = [&](uint32_t w, uint32_t h, uint32_t st) {
            xwm_surface_configure c{win, w, h,
                                    xwm_configure_state_bit(st) |
                                        xwm_configure_state_bit(XDG_TOPLEVEL_STATE_ACTIVATED)};
            viewer_send(&out.v, XWM_MSG_SURFACE_CONFIGURE, &c, sizeof(c));
        };
        xdg_toplevel_set_maximized(t.tl);
        wl_display_flush(app.dpy);
        CHECK(pump_until([&] { return requested(1); }, 3000),
              "maximize didn't reach the outer viewer");
        outer_configure(300, 200, XDG_TOPLEVEL_STATE_MAXIMIZED);
        CHECK(pump_until(
                  [&] {
                      return cfg.w == 300 && cfg.h == 200 &&
                             has_state(XDG_TOPLEVEL_STATE_MAXIMIZED);
                  },
                  3000),
              "the outer maximized configure reached the app as %dx%d", cfg.w, cfg.h);
        xdg_toplevel_set_fullscreen(t.tl, nullptr);
        wl_display_flush(app.dpy);
        CHECK(pump_until([&] { return requested(3); }, 3000),
              "fullscreen didn't reach the outer viewer");
        outer_configure(400, 300, XDG_TOPLEVEL_STATE_FULLSCREEN);
        CHECK(pump_until(
                  [&] {
                      return cfg.w == 400 && cfg.h == 300 &&
                             has_state(XDG_TOPLEVEL_STATE_FULLSCREEN);
                  },
                  3000),
              "the outer fullscreen configure reached the app as %dx%d", cfg.w, cfg.h);
        xdg_toplevel_unset_fullscreen(t.tl);
        xdg_toplevel_unset_maximized(t.tl);
        xdg_toplevel_set_minimized(t.tl);
        wl_display_flush(app.dpy);
        CHECK(pump_until([&] { return requested(2) && requested(0) && requested(4); }, 3000),
              "unfullscreen, unmaximize or minimize didn't reach the outer viewer");
        outer_configure(W, H, XDG_TOPLEVEL_STATE_ACTIVATED);
        CHECK(pump_until([&] { return cfg.w == W && cfg.h == H; }, 3000),
              "the outer restoring configure reached the app as %dx%d", cfg.w, cfg.h);

        // A dialog of the window
        const char *dtitle = "nested-dialog";
        Toplevel    dlg;
        dlg.surf = wl_compositor_create_surface(app.comp);
        dlg.xs   = xdg_wm_base_get_xdg_surface(app.wm, dlg.surf);
        dlg.tl   = xdg_surface_get_toplevel(dlg.xs);
        xdg_surface_add_listener(dlg.xs, &harness_xs_listener, &dlg);
        xdg_toplevel_set_title(dlg.tl, dtitle);
        xdg_toplevel_set_parent(dlg.tl, t.tl);
        wl_surface_commit(dlg.surf);
        wl_display_roundtrip(app.dpy);
        wl_surface_attach(dlg.surf, make_buffer(&app, 20, 20, 0xff445566), 0, 0);
        wl_surface_commit(dlg.surf);
        wl_display_flush(app.dpy);
        uint32_t dw = 0;
        CHECK(pump_until(
                  [&] {
                      dw = window_id(dtitle);
                      return dw && out.parents.count(dw) && out.parents[dw] == win;
                  },
                  3000),
              "the dialog's parent outside is %u, want %u", dw ? out.parents[dw] : 0, win);
        xdg_toplevel_destroy(dlg.tl);
        xdg_surface_destroy(dlg.xs);
        wl_surface_destroy(dlg.surf);

        // The window menu, after a right click
        in.press_serial = 0;
        send_ptr(win, XWM_PTR_ENTER, 10, 10);
        send_ptr(win, XWM_PTR_BUTTON, 10, 10, 0x111, WL_POINTER_BUTTON_STATE_PRESSED);
        CHECK(pump_until([] { return in.press_serial != 0; }, 3000), "no press for the menu");
        xdg_toplevel_show_window_menu(t.tl, app.seat, in.press_serial, 7, 8);
        wl_display_flush(app.dpy);
        CHECK(pump_until([&] { return !out.menus.empty(); }, 3000),
              "the window menu didn't reach the outer viewer");
        if (!out.menus.empty())
            CHECK(out.menus[0].surface_id == win && out.menus[0].x == 7 && out.menus[0].y == 8,
                  "window menu for %u at %d,%d, want %u at 7,8", out.menus[0].surface_id,
                  out.menus[0].x, out.menus[0].y, win);
        send_ptr(win, XWM_PTR_BUTTON, 10, 10, 0x111, WL_POINTER_BUTTON_STATE_RELEASED);
    }

    // 7f. Decorations through xw-view
    CHECK(deco_mgr, "no zxdg_decoration_manager_v1");
    if (deco_mgr) {
        static uint32_t                                   app_mode = 0;
        static const zxdg_toplevel_decoration_v1_listener dl       = {
            [](void *, zxdg_toplevel_decoration_v1 *, uint32_t m) { app_mode = m; }};
        zxdg_toplevel_decoration_v1 *deco =
            zxdg_decoration_manager_v1_get_toplevel_decoration(deco_mgr, t.tl);
        zxdg_toplevel_decoration_v1_add_listener(deco, &dl, nullptr);
        zxdg_toplevel_decoration_v1_set_mode(deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        wl_display_flush(app.dpy);
        CHECK(pump_until(
                  [&] {
                      return app_mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE &&
                             out.decorations[win] == XWM_DECORATION_SERVER_SIDE;
                  },
                  3000),
              "server side: app %u, xw-view's window outside %u", app_mode, out.decorations[win]);
        // The outer viewer stops granting them: refused, reported, CSD
        xwm_viewer_features none{0};
        viewer_send(&out.v, XWM_MSG_VIEWER_FEATURES, &none, sizeof(none));
        CHECK(pump_until(
                  [&] {
                      return app_mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE &&
                             out.decorations[win] == XWM_DECORATION_CLIENT_SIDE;
                  },
                  3000),
              "refused: app %u, xw-view's window outside %u", app_mode, out.decorations[win]);
        zxdg_toplevel_decoration_v1_destroy(deco);
    }

    CHECK(stop_viewer(viewer), "xw-view didn't exit 0 on SIGTERM");

    // 8. Real popups
    out.titles.clear();
    viewer = spawn_viewer(true);
    win    = 0;
    CHECK(pump_until([&] { return (win = window_id(APP_TITLE)) && shows(win, px); }, 10000),
          "--real-popups: the window didn't come back");
    if (win) {
        in.press_serial = 0;
        send_ptr(win, XWM_PTR_ENTER, 5, 5);
        send_ptr(win, XWM_PTR_BUTTON, 5, 5, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
        CHECK(pump_until([] { return in.press_serial != 0; }, 3000), "no press for the grab");

        Popup           pop;
        xdg_positioner *pos = xdg_wm_base_create_positioner(app.wm);
        xdg_positioner_set_size(pos, 30, 20);
        xdg_positioner_set_anchor_rect(pos, 5, 5, 1, 1);
        xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
        xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        pop.surf = wl_compositor_create_surface(app.comp);
        pop.xs   = xdg_wm_base_get_xdg_surface(app.wm, pop.surf);
        xdg_surface_add_listener(pop.xs, &pxs_listener, &pop);
        pop.pp = xdg_surface_get_popup(pop.xs, t.xs, pos);
        xdg_popup_add_listener(pop.pp, &pp_listener, &pop);
        xdg_positioner_destroy(pos);
        xdg_popup_grab(pop.pp, app.seat, in.press_serial);
        wl_surface_commit(pop.surf);
        CHECK(pump_until([&] { return pop.configured || pop.done; }, 3000),
              "the popup wasn't configured");
        CHECK(!pop.done, "the popup was dismissed at once");
        CHECK(pop.x == 6 && pop.y == 6, "popup configured at %d,%d, want 6,6", pop.x, pop.y);
        wl_surface_attach(pop.surf, make_buffer(&app, 30, 20, 0xff00ff00), 0, 0);
        wl_surface_commit(pop.surf);

        uint32_t popup_id = 0;
        CHECK(pump_until(
                  [&] {
                      for (const auto &[id, sn] : out.surfaces)
                          if (sn.parent_id == win && sn.role == XWM_SURFACE_ROLE_POPUP)
                              popup_id = id;
                      return popup_id != 0 && out.fbs.count(popup_id) &&
                             out.fbs[popup_id].width == 30;
                  },
                  3000),
              "the real popup didn't reach the outer viewer");
        if (popup_id) {
            const auto &sn = out.surfaces[popup_id];
            CHECK(sn.popup_x == 6 && sn.popup_y == 6, "outside, the popup is at %d,%d, want 6,6",
                  sn.popup_x, sn.popup_y);
        }

        send_ptr(win, XWM_PTR_BUTTON, 5, 5, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
        click(win, 60, 44); // outside the popup
        CHECK(pump_until([&] { return pop.done; }, 3000),
              "a click outside didn't dismiss the popup");

        // A popup on a window with a title bar above it
        const char *title = "nested-popup-geometry";
        Toplevel    g;
        CHECK(map_toplevel(&app, &g, 64, 48, title), "geometry toplevel");
        wl_surface    *bar  = wl_compositor_create_surface(app.comp);
        wl_subsurface *sbar = wl_subcompositor_get_subsurface(app.sub, bar, g.surf);
        wl_subsurface_set_position(sbar, 0, -10);
        wl_surface_attach(bar, make_buffer(&app, 64, 10, 0xff202020), 0, 0);
        wl_surface_commit(bar);
        xdg_surface_set_window_geometry(g.xs, 0, -10, 64, 58);
        wl_surface_attach(g.surf, make_buffer(&app, 64, 48, 0xff808080), 0, 0);
        wl_surface_damage(g.surf, 0, 0, 64, 48);
        wl_surface_commit(g.surf);
        uint32_t gw = 0;
        CHECK(pump_until(
                  [&] {
                      gw = window_id(title);
                      return gw && out.geometries.count(gw) && out.geometries[gw].y == -10;
                  },
                  5000),
              "the title-bar window didn't reach the outer viewer with its geometry");
        Popup           gp;
        xdg_positioner *gpos = xdg_wm_base_create_positioner(app.wm);
        xdg_positioner_set_size(gpos, 34, 24);
        xdg_positioner_set_anchor_rect(gpos, 5, 5, 1, 1);
        xdg_positioner_set_anchor(gpos, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
        xdg_positioner_set_gravity(gpos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        xdg_positioner_set_parent_size(gpos, 64, 58);
        xdg_positioner_set_parent_configure(gpos, g.configured_serial);
        gp.surf = wl_compositor_create_surface(app.comp);
        gp.xs   = xdg_wm_base_get_xdg_surface(app.wm, gp.surf);
        xdg_surface_add_listener(gp.xs, &pxs_listener, &gp);
        gp.pp = xdg_surface_get_popup(gp.xs, g.xs, gpos);
        xdg_popup_add_listener(gp.pp, &pp_listener, &gp);
        xdg_positioner_destroy(gpos);
        xdg_surface_set_window_geometry(gp.xs, -2, -2, 34, 24);
        wl_surface_commit(gp.surf);
        CHECK(pump_until([&] { return gp.configured || gp.done; }, 3000),
              "the title-bar window's popup wasn't configured");
        CHECK(gp.x == 6 && gp.y == 6, "title-bar window's popup configured at %d,%d, want 6,6",
              gp.x, gp.y);
        CHECK(out.last_place.parent_id == gw && out.last_place_parent.parent_width == 64 &&
                  out.last_place_parent.parent_height == 58 &&
                  (out.last_place.flags & XWM_POPUP_PLACE_PARENT_CONFIGURE),
              "the outer server's POPUP_PLACE for it: parent %u, parent size %dx%d, flags %#x",
              out.last_place.parent_id, out.last_place_parent.parent_width,
              out.last_place_parent.parent_height, out.last_place.flags);
        wl_surface_attach(gp.surf, make_buffer(&app, 30, 20, 0xff0000ff), 0, 0);
        wl_surface_commit(gp.surf);
        // Its surface is 2,2 inside its geometry, which is 6,6 from the
        // window's geometry, which starts 10 above the image: 8,-2
        uint32_t gpid = 0;
        CHECK(pump_until(
                  [&] {
                      for (const auto &[id, sn] : out.surfaces)
                          if (sn.parent_id == gw && sn.role == XWM_SURFACE_ROLE_POPUP) gpid = id;
                      return gpid && out.fbs.count(gpid) && out.fbs[gpid].width == 30;
                  },
                  3000),
              "the title-bar window's popup didn't reach the outer viewer");
        if (gpid) {
            const auto &sn = out.surfaces[gpid];
            CHECK(sn.popup_x == 8 && sn.popup_y == -2,
                  "outside, the title-bar window's popup is at %d,%d, want 8,-2", sn.popup_x,
                  sn.popup_y);
        }
        xdg_popup_destroy(gp.pp);
        xdg_surface_destroy(gp.xs);
        wl_surface_destroy(gp.surf);
    }
    CHECK(stop_viewer(viewer), "xw-view (--real-popups) didn't exit 0 on SIGTERM");

    app_close(&app);
    viewer_close(&out.v);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
