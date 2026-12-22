/*
 * test_primary_selection: zwp_primary_selection_v1 between apps and the
 * primary viewer, and two clipboard rules it shares.
 *
 *  1. The focused app's selection reaches the viewer as PSEL_OFFER.
 *  2. PSEL_REQ reads it from the app (PSEL_DATA).
 *  3. PSEL_INCOMING is offered to the app; receiving it asks the viewer
 *     (PSEL_FETCH) and the viewer's PSEL_FETCHED reaches the app's pipe.
 *     A MIME type that wasn't offered gets EOF.
 *  4. A device made after the incoming selection gets it at once.
 *  5. An app without keyboard focus or an input serial can't set it (its
 *     source is cancelled, the viewer hears nothing).
 *  6. A source replaced by another is cancelled; destroying the current
 *     one sends PSEL_CLEAR.
 *  7. Apps are offered the primary viewer's selection: a new primary that
 *     reported none clears it, its report is offered, and the old
 *     primary's comes back with it.  A primary viewer older than protocol
 *     14 gets no PSEL_* and can't be asked: receiving gets EOF at once.
 *  8. Clipboard: a wl_data_device made after the viewer's SEL_INCOMING gets
 *     the selection at once, and a replaced wl_data_source is cancelled.
 *  9. An app without keyboard focus isn't offered either selection, not
 *     even on a device it makes or when the viewer reports a new one; it
 *     gets both when it gains focus, before wl_keyboard.enter (telling an
 *     app that is still starting up crashes GTK 4.18).  The app losing
 *     focus keeps what it had until it gets focus back.
 * 10. Matching formats still need fresh offers on takeover and disconnect.
 * 11. With no viewer left, apps are offered no selection.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_primary_selection <viewer-socket-path>
 */
#define TEST_NAME "test_primary_selection"
#include "harness.hpp"
#include "../primary-selection-unstable-v1-client.h"

#include <linux/input-event-codes.h>
#include <string>

static zwp_primary_selection_device_manager_v1 *pmgr = nullptr;
static void reg_global(void *, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    if (!strcmp(iface, zwp_primary_selection_device_manager_v1_interface.name))
        pmgr = (zwp_primary_selection_device_manager_v1 *)wl_registry_bind(
            r, name, &zwp_primary_selection_device_manager_v1_interface, 1);
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static bool bind_pmgr(App *a)
{
    pmgr           = nullptr;
    wl_registry *r = wl_display_get_registry(a->dpy);
    wl_registry_add_listener(r, &reg_listener, nullptr);
    wl_display_roundtrip(a->dpy);
    return pmgr != nullptr;
}

// --- sources: what the app offers ---
struct Source {
    std::string data;
    bool        cancelled = false;
    int         sends     = 0;
};
static void src_send(void *d, zwp_primary_selection_source_v1 *, const char *, int32_t fd)
{
    auto *s = (Source *)d;
    s->sends++;
    if (write(fd, s->data.data(), s->data.size()) < 0) perror("write");
    close(fd);
}
static void src_cancelled(void *d, zwp_primary_selection_source_v1 *)
{
    ((Source *)d)->cancelled = true;
}
static const zwp_primary_selection_source_v1_listener src_listener = {src_send, src_cancelled};

static zwp_primary_selection_source_v1 *make_source(Source                             *s,
                                                    std::initializer_list<const char *> mimes)
{
    auto *src = zwp_primary_selection_device_manager_v1_create_source(pmgr);
    for (const char *m : mimes) zwp_primary_selection_source_v1_offer(src, m);
    zwp_primary_selection_source_v1_add_listener(src, &src_listener, s);
    return src;
}

// --- devices: what the app is offered ---
struct Device {
    zwp_primary_selection_offer_v1 *pending = nullptr; // announced, not yet the selection
    zwp_primary_selection_offer_v1 *offer   = nullptr; // the selection
    std::vector<std::string>        pending_mimes, mimes;
    int                             selections = 0;
};
static void offer_mime(void *d, zwp_primary_selection_offer_v1 *, const char *m)
{
    ((Device *)d)->pending_mimes.emplace_back(m);
}
static const zwp_primary_selection_offer_v1_listener offer_listener = {offer_mime};
static void dev_data_offer(void                           *d, zwp_primary_selection_device_v1 *,
                           zwp_primary_selection_offer_v1 *o)
{
    auto *dev    = (Device *)d;
    dev->pending = o;
    dev->pending_mimes.clear();
    zwp_primary_selection_offer_v1_add_listener(o, &offer_listener, dev);
}
static void dev_selection(void                           *d, zwp_primary_selection_device_v1 *,
                          zwp_primary_selection_offer_v1 *o)
{
    auto *dev = (Device *)d;
    dev->selections++;
    dev->offer = o;
    dev->mimes = o ? dev->pending_mimes : std::vector<std::string>{};
}
static const zwp_primary_selection_device_v1_listener dev_listener = {dev_data_offer,
                                                                      dev_selection};

static zwp_primary_selection_device_v1 *make_device(App *a, Device *d)
{
    auto *dev = zwp_primary_selection_device_manager_v1_get_device(pmgr, a->seat);
    zwp_primary_selection_device_v1_add_listener(dev, &dev_listener, d);
    return dev;
}

// --- helpers ---
static std::vector<std::string> mimes_of(const Msg &m)
{
    std::vector<std::string> out;
    if (m.data.size() < 4) return out;
    uint32_t n;
    memcpy(&n, m.data.data(), 4);
    size_t pos = 4;
    while (out.size() < n && pos < m.data.size()) {
        std::string s((const char *)m.data.data() + pos,
                      strnlen((const char *)m.data.data() + pos, m.data.size() - pos));
        pos += s.size() + 1;
        out.push_back(s);
    }
    return out;
}

static std::vector<uint8_t> mime_list(std::initializer_list<const char *> mimes)
{
    std::vector<uint8_t> out(4);
    uint32_t             n = (uint32_t)mimes.size();
    memcpy(out.data(), &n, 4);
    for (const char *m : mimes) out.insert(out.end(), m, m + strlen(m) + 1);
    return out;
}

static std::string data_of(const Msg &m)
{
    auto h = payload<xwm_sel_reply>(m);
    if (m.data.size() < sizeof(h)) return "<short>";
    return std::string((const char *)m.data.data() + sizeof(h),
                       std::min((size_t)h.nbytes, m.data.size() - sizeof(h)));
}

static bool is_psel(const Msg &m)
{
    return m.type >= XWM_MSG_PSEL_OFFER && m.type <= XWM_MSG_PSEL_FETCHED;
}

// Read fd to EOF within ms (dispatching nothing: the server writes it).
static bool read_all(int fd, std::string *out, int ms)
{
    long deadline = now_ms() + ms;
    out->clear();
    for (;;) {
        long left = deadline - now_ms();
        if (left <= 0) return false;
        pollfd pfd{fd, POLLIN, 0};
        if (poll(&pfd, 1, (int)left) <= 0) return false;
        char    buf[256];
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n == 0) return true;
        if (n < 0) return false;
        out->append(buf, (size_t)n);
    }
}

// Let the app's events (and the server) catch up.
static void settle(App *a)
{
    for (int i = 0; i < 3; ++i) {
        wl_display_roundtrip(a->dpy);
        usleep(20000);
    }
}

// --- clipboard (8) ---
struct DataDev {
    wl_data_offer           *offer = nullptr;
    std::vector<std::string> pending_mimes, mimes;
    int                      selections = 0;
};
static void dd_offer_mime(void *d, wl_data_offer *, const char *m)
{
    ((DataDev *)d)->pending_mimes.emplace_back(m);
}
static void                         dd_offer_actions(void *, wl_data_offer *, uint32_t) {}
static void                         dd_offer_action(void *, wl_data_offer *, uint32_t) {}
static const wl_data_offer_listener dd_offer_listener = {dd_offer_mime, dd_offer_actions,
                                                         dd_offer_action};
static void                         dd_data_offer(void *d, wl_data_device *, wl_data_offer *o)
{
    ((DataDev *)d)->pending_mimes.clear();
    wl_data_offer_add_listener(o, &dd_offer_listener, d);
}
static void dd_enter(void *, wl_data_device *, uint32_t, wl_surface *, wl_fixed_t, wl_fixed_t,
                     wl_data_offer *)
{
}
static void dd_leave(void *, wl_data_device *) {}
static void dd_motion(void *, wl_data_device *, uint32_t, wl_fixed_t, wl_fixed_t) {}
static void dd_drop(void *, wl_data_device *) {}
static void dd_selection(void *d, wl_data_device *, wl_data_offer *o)
{
    auto *dd = (DataDev *)d;
    dd->selections++;
    dd->offer = o;
    dd->mimes = o ? dd->pending_mimes : std::vector<std::string>{};
}
static const wl_data_device_listener dd_listener        = {dd_data_offer, dd_enter, dd_leave,
                                                           dd_motion,     dd_drop,  dd_selection};
static bool                          data_src_cancelled = false;
static void                          ds_target(void *, wl_data_source *, const char *) {}
static void ds_send(void *, wl_data_source *, const char *, int32_t fd) { close(fd); }
static void ds_cancelled(void *, wl_data_source *) { data_src_cancelled = true; }
static const wl_data_source_listener ds_listener = {ds_target, ds_send, ds_cancelled};

// --- keyboard (9): how many selections each device had at enter ---
struct EnterProbe {
    const Device  *psel;
    const DataDev *clip;
    int            psel_at_enter = -1, clip_at_enter = -1;
};
static void kb_keymap(void *, wl_keyboard *, uint32_t, int32_t fd, uint32_t) { close(fd); }
static void kb_enter(void *d, wl_keyboard *, uint32_t, wl_surface *, wl_array *)
{
    auto *p          = (EnterProbe *)d;
    p->psel_at_enter = p->psel->selections;
    p->clip_at_enter = p->clip->selections;
}
static void kb_leave(void *, wl_keyboard *, uint32_t, wl_surface *) {}
static void kb_key(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t) {}
static void kb_mods(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
static void kb_repeat(void *, wl_keyboard *, int32_t, int32_t) {}
static const wl_keyboard_listener kb_listener = {kb_keymap, kb_enter, kb_leave,
                                                 kb_key,    kb_mods,  kb_repeat};

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    Viewer v; // primary, newest version
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");
    App a;
    if (!app_open(&a) || !a.seat || !a.ddm || !bind_pmgr(&a)) {
        fprintf(stderr, TEST_NAME ": FAIL: can't connect the app / no primary selection global\n");
        return 1;
    }
    Toplevel t; // mapping it gives the app keyboard focus
    CHECK(map_toplevel(&a, &t, 32, 32, "psel"), "toplevel");
    Msg m;
    CHECK(viewer_wait_type(&v, &a, XWM_MSG_SURFACE_NEW, 2000, &m), "no SURFACE_NEW");
    const uint32_t a_sid = payload<xwm_surface_new>(m).surface_id;
    Device         d1;
    auto          *dev1 = make_device(&a, &d1);
    settle(&a);

    // 1.
    Source s1{"primary from the app"};
    auto  *src1 = make_source(&s1, {"text/plain;charset=utf-8", "TEXT"});
    zwp_primary_selection_device_v1_set_selection(dev1, src1, 0);
    wl_display_flush(a.dpy);
    CHECK(viewer_wait_type(&v, &a, XWM_MSG_PSEL_OFFER, 2000, &m), "step 1: no PSEL_OFFER");
    auto offered = mimes_of(m);
    CHECK(offered.size() == 2 && offered[0] == "text/plain;charset=utf-8" && offered[1] == "TEXT",
          "step 1: PSEL_OFFER mimes (%zu)", offered.size());

    // 2.
    {
        xwm_sel_request req{};
        req.request_id = 82;
        strcpy(req.mime, "TEXT");
        viewer_send(&v, XWM_MSG_PSEL_REQ, &req, sizeof(req));
        CHECK(viewer_wait_type(&v, &a, XWM_MSG_PSEL_DATA, 2000, &m), "step 2: no PSEL_DATA");
        CHECK(payload<xwm_sel_reply>(m).request_id == req.request_id, "step 2: wrong reply ID");
        CHECK(data_of(m) == s1.data, "step 2: PSEL_DATA '%s'", data_of(m).c_str());
        CHECK(!strcmp(payload<xwm_sel_reply>(m).mime, "TEXT"), "step 2: PSEL_DATA mime");
    }

    auto fetch_selection = [&](Viewer &owner, DataDev *clipboard, uint64_t &id) {
        int fds[2];
        if ((clipboard ? !clipboard->offer : !d1.offer) || pipe(fds) < 0) return -1;
        if (clipboard)
            wl_data_offer_receive(clipboard->offer, "UTF8_STRING", fds[1]);
        else
            zwp_primary_selection_offer_v1_receive(d1.offer, "UTF8_STRING", fds[1]);
        close(fds[1]);
        wl_display_flush(a.dpy);
        Msg  fetch;
        auto type = clipboard ? XWM_MSG_SEL_FETCH : XWM_MSG_PSEL_FETCH;
        CHECK(viewer_wait_type(&owner, &a, type, 2000, &fetch), "missing fetch 0x%x", type);
        auto req = payload<xwm_sel_request>(fetch);
        id       = req.request_id;
        CHECK(id && !strcmp(req.mime, "UTF8_STRING"), "missing ID or wrong MIME");
        return fds[0];
    };
    auto send_reply = [&](Viewer &owner, bool clipboard, uint64_t id, const std::string &bytes) {
        xwm_sel_reply        hdr{"UTF8_STRING", (uint32_t)bytes.size(), id};
        std::vector<uint8_t> data(sizeof(hdr));
        memcpy(data.data(), &hdr, sizeof(hdr));
        data.insert(data.end(), bytes.begin(), bytes.end());
        viewer_send(&owner, clipboard ? XWM_MSG_SEL_FETCHED : XWM_MSG_PSEL_FETCHED, data.data(),
                    (uint32_t)data.size());
    };
    auto receive = [&](uint64_t &id) { return fetch_selection(v, nullptr, id); };
    auto answer  = [&](uint64_t id, const std::string &bytes) { send_reply(v, false, id, bytes); };
    auto expect  = [](int fd, const std::string &bytes) {
        std::string got;
        CHECK(fd >= 0 && read_all(fd, &got, 2000) && got == bytes,
               "expected '%s' then EOF, got '%s'", bytes.c_str(), got.c_str());
        if (fd >= 0) close(fd);
    };

    // 3.
    {
        auto list = mime_list({"text/plain", "UTF8_STRING"});
        viewer_send(&v, XWM_MSG_PSEL_INCOMING, list.data(), (uint32_t)list.size());
        long deadline = now_ms() + 2000;
        while (d1.mimes.size() != 2 && now_ms() < deadline) settle(&a);
        CHECK(d1.offer && d1.mimes.size() == 2 && d1.mimes[0] == "text/plain",
              "step 3: incoming selection not offered (%zu mimes)", d1.mimes.size());
        if (d1.offer) {
            uint64_t first = 0, second = 0;
            int      one = receive(first);
            int      two = receive(second);
            CHECK(first != second, "concurrent requests reused an ID");
            answer(second, "second");
            expect(two, "second");
            answer(second, "duplicate");
            answer(first, "first");
            expect(one, "first");

            // Replacing an offer invalidates requests even with identical MIME types.
            one = receive(first);
            viewer_send(&v, XWM_MSG_PSEL_INCOMING, list.data(), (uint32_t)list.size());
            expect(one, "");
            settle(&a);
            two = receive(second);
            answer(first, "stale");
            answer(second, "replacement");
            expect(two, "replacement");

            int         p[2];
            std::string got;
            // Not offered: EOF without asking the viewer
            CHECK(pipe(p) == 0, "pipe");
            zwp_primary_selection_offer_v1_receive(d1.offer, "image/png", p[1]);
            close(p[1]);
            wl_display_flush(a.dpy);
            CHECK(read_all(p[0], &got, 2000) && got.empty(), "step 3: unoffered type not EOF");
            close(p[0]);
            CHECK(!viewer_wait(&v, &a, is_psel, 300, &m), "step 3: unoffered type sent 0x%x",
                  m.type);
        }
    }

    // 4.
    {
        Device d2;
        auto  *dev2 = make_device(&a, &d2);
        settle(&a);
        CHECK(d2.selections == 1 && d2.mimes.size() == 2,
              "step 4: late device: %d selections, %zu mimes", d2.selections, d2.mimes.size());
        zwp_primary_selection_device_v1_destroy(dev2);
    }

    // 5. An app with no focus and no serial
    {
        App b;
        CHECK(app_open(&b) && b.seat, "app b");
        zwp_primary_selection_device_manager_v1 *amgr = pmgr;
        CHECK(bind_pmgr(&b), "app b: no global");
        Source sb{"background"};
        auto  *bsrc = make_source(&sb, {"text/plain"});
        auto  *bdev = zwp_primary_selection_device_manager_v1_get_device(pmgr, b.seat);
        zwp_primary_selection_device_v1_set_selection(bdev, bsrc, 0);
        settle(&b);
        CHECK(sb.cancelled, "step 5: unfocused app's source not cancelled");
        CHECK(!viewer_wait(&v, &a, is_psel, 300, &m), "step 5: viewer got 0x%x", m.type);
        app_close(&b);
        pmgr = amgr;
    }

    // 6. Replaced, then destroyed
    {
        Source s2{"second"};
        auto  *src2 = make_source(&s2, {"text/plain"});
        zwp_primary_selection_device_v1_set_selection(dev1, src2, 0);
        wl_display_flush(a.dpy);
        CHECK(viewer_wait_type(&v, &a, XWM_MSG_PSEL_OFFER, 2000), "step 6: no PSEL_OFFER");
        settle(&a);
        CHECK(s1.cancelled, "step 6: replaced source not cancelled");
        CHECK(!s2.cancelled, "step 6: current source cancelled");
        zwp_primary_selection_source_v1_destroy(src2);
        wl_display_flush(a.dpy);
        CHECK(viewer_wait_type(&v, &a, XWM_MSG_PSEL_CLEAR, 2000), "step 6: no PSEL_CLEAR");
    }

    // 7. A primary viewer at 13
    {
        uint64_t pending_id = 0;
        int      pending    = receive(pending_id);
        Viewer   old;
        old.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", argv[1]);
        CHECK(connect(old.fd, (sockaddr *)&addr, sizeof(addr)) == 0, "old connect");
        CHECK(viewer_wait_type(&old, nullptr, XWM_MSG_HELLO, 2000), "old HELLO");
        xwm_attach_ack ack{13};
        viewer_send(&old, XWM_MSG_ATTACH_ACK, &ack, sizeof(ack));
        // Keyboard input claims primary: apps are offered its selections,
        // and it has reported none
        xwm_input_key k{};
        k.key   = KEY_A;
        k.state = WL_KEYBOARD_KEY_STATE_PRESSED;
        viewer_send(&old, XWM_MSG_INPUT_KEY, &k, sizeof(k));
        settle(&a);
        expect(pending, "");
        // A former primary still needs a terminal response, including for drags.
        xwm_sel_request stale{"text/plain", 123};
        for (auto type : {XWM_MSG_PSEL_REQ, XWM_MSG_DND_DATA_REQ, XWM_MSG_SEL_REQ}) {
            auto reply = type == XWM_MSG_PSEL_REQ       ? XWM_MSG_PSEL_DATA
                         : type == XWM_MSG_DND_DATA_REQ ? XWM_MSG_DND_DATA
                                                        : XWM_MSG_SEL_DATA;
            ++stale.request_id;
            viewer_send(&v, type, &stale, sizeof(stale));
            CHECK(viewer_wait_type(&v, &a, reply, 2000, &m) &&
                      payload<xwm_sel_reply>(m).request_id == stale.request_id &&
                      payload<xwm_sel_reply>(m).nbytes == 0,
                  "former primary did not receive a failure reply");
        }
        CHECK(!d1.offer, "step 7: the old primary's selection still offered");
        // Its real selection is offered, but it can't be asked for the data
        auto list = mime_list({"text/plain"});
        viewer_send(&old, XWM_MSG_PSEL_INCOMING, list.data(), (uint32_t)list.size());
        settle(&a);
        CHECK(d1.offer && d1.mimes.size() == 1, "step 7: new primary's selection not offered");

        Source s3{"third"};
        auto  *src3 = make_source(&s3, {"text/plain"});
        zwp_primary_selection_device_v1_set_selection(dev1, src3, 0);
        wl_display_flush(a.dpy);
        CHECK(!viewer_wait(&old, &a, is_psel, 300, &m), "step 7: viewer at 13 got 0x%x", m.type);
        CHECK(!viewer_wait(&v, &a, is_psel, 100, &m), "step 7: non-primary viewer got 0x%x",
              m.type);
        if (d1.offer) {
            int p[2];
            CHECK(pipe(p) == 0, "pipe");
            zwp_primary_selection_offer_v1_receive(d1.offer, "text/plain", p[1]);
            close(p[1]);
            wl_display_flush(a.dpy);
            std::string got;
            CHECK(read_all(p[0], &got, 2000) && got.empty(), "step 7: receive not EOF");
            close(p[0]);
        }
        zwp_primary_selection_source_v1_destroy(src3);
        // Give primary back to v: its selection (step 3) is offered again
        viewer_send(&v, XWM_MSG_INPUT_KEY, &k, sizeof(k));
        k.state = WL_KEYBOARD_KEY_STATE_RELEASED;
        viewer_send(&v, XWM_MSG_INPUT_KEY, &k, sizeof(k));
        settle(&a);
        CHECK(d1.offer && d1.mimes.size() == 2, "step 7: v's selection not offered again (%zu)",
              d1.mimes.size());
        viewer_close(&old);
    }

    // 8. Clipboard
    {
        auto list = mime_list({"text/plain", "STRING"});
        viewer_send(&v, XWM_MSG_SEL_INCOMING, list.data(), (uint32_t)list.size());
        settle(&a);
        DataDev dd;
        auto   *ddev = wl_data_device_manager_get_data_device(a.ddm, a.seat);
        wl_data_device_add_listener(ddev, &dd_listener, &dd);
        settle(&a);
        CHECK(dd.selections == 1 && dd.mimes.size() == 2 && dd.mimes[1] == "STRING",
              "step 8: late data device: %d selections, %zu mimes", dd.selections, dd.mimes.size());

        auto *c1 = wl_data_device_manager_create_data_source(a.ddm);
        wl_data_source_offer(c1, "text/plain");
        wl_data_source_add_listener(c1, &ds_listener, nullptr);
        wl_data_device_set_selection(ddev, c1, 0);
        auto *c2 = wl_data_device_manager_create_data_source(a.ddm);
        wl_data_source_offer(c2, "text/plain");
        wl_data_device_set_selection(ddev, c2, 0);
        settle(&a);
        CHECK(data_src_cancelled, "step 8: replaced wl_data_source not cancelled");
        wl_data_device_set_selection(ddev, nullptr, 0);
        wl_data_source_destroy(c1);
        wl_data_source_destroy(c2);
        wl_data_device_release(ddev);
        settle(&a);
    }

    // 9. Offered only with keyboard focus
    {
        App b;
        CHECK(app_open(&b) && b.seat && b.ddm, "app b");
        zwp_primary_selection_device_manager_v1 *amgr = pmgr;
        CHECK(bind_pmgr(&b), "app b: no global");
        Device  bd;
        auto   *bdev = make_device(&b, &bd);
        DataDev bdd;
        auto   *bddev = wl_data_device_manager_get_data_device(b.ddm, b.seat);
        wl_data_device_add_listener(bddev, &dd_listener, &bdd);
        EnterProbe probe{&bd, &bdd};
        auto      *kb = wl_seat_get_keyboard(b.seat);
        wl_keyboard_add_listener(kb, &kb_listener, &probe);
        settle(&b);
        CHECK(bd.selections == 0 && bdd.selections == 0,
              "step 9: unfocused app offered %d primary / %d clipboard selections", bd.selections,
              bdd.selections);
        // A new report while it is unfocused: not offered to it either
        auto list = mime_list({"text/plain", "TEXT"});
        viewer_send(&v, XWM_MSG_PSEL_INCOMING, list.data(), (uint32_t)list.size());
        settle(&a);
        settle(&b);
        CHECK(bd.selections == 0, "step 9: unfocused app offered a new primary selection");
        CHECK(d1.mimes.size() == 2 && d1.mimes[1] == "TEXT",
              "step 9: focused app not offered the new primary selection");
        // Mapping a window gives it focus: both selections, before enter
        const int a_selections = d1.selections;
        Toplevel  tb;
        CHECK(map_toplevel(&b, &tb, 32, 32, "psel-b"), "toplevel b");
        settle(&b);
        CHECK(probe.psel_at_enter == 1 && probe.clip_at_enter == 1,
              "step 9: at enter the app had %d primary / %d clipboard selections",
              probe.psel_at_enter, probe.clip_at_enter);
        CHECK(bd.mimes.size() == 2 && bd.mimes[1] == "TEXT", "step 9: primary mimes (%zu)",
              bd.mimes.size());
        CHECK(bdd.mimes.size() == 2 && bdd.mimes[1] == "STRING", "step 9: clipboard mimes (%zu)",
              bdd.mimes.size());
        // A report while b has focus reaches b, not a
        list = mime_list({"text/plain", "UTF8_STRING"});
        viewer_send(&v, XWM_MSG_PSEL_INCOMING, list.data(), (uint32_t)list.size());
        settle(&b);
        settle(&a);
        CHECK(bd.selections == 2 && bd.mimes[1] == "UTF8_STRING",
              "step 9: focused app b not offered the new selection (%d)", bd.selections);
        CHECK(d1.selections == a_selections, "step 9: unfocused app a offered a selection");
        // Focus back to a: it gets the current one
        xwm_input_key k{};
        k.surface_id = a_sid;
        k.key        = XWM_KEY_MODIFIERS_ONLY;
        viewer_send(&v, XWM_MSG_INPUT_KEY, &k, sizeof(k));
        settle(&a);
        CHECK(d1.selections == a_selections + 1 && d1.mimes.size() == 2 &&
                  d1.mimes[1] == "UTF8_STRING",
              "step 9: app a not offered the selection with focus (%d)", d1.selections);
        wl_keyboard_destroy(kb);
        wl_data_device_release(bddev);
        zwp_primary_selection_device_v1_destroy(bdev);
        app_close(&b);
        pmgr = amgr;
    }

    // 10. Two viewers with identical formats but different contents.
    {
        DataDev dd;
        auto   *device = wl_data_device_manager_get_data_device(a.ddm, a.seat);
        wl_data_device_add_listener(device, &dd_listener, &dd);
        auto list = mime_list({"text/plain", "UTF8_STRING"});
        viewer_send(&v, XWM_MSG_SEL_INCOMING, list.data(), (uint32_t)list.size());
        settle(&a);
        Viewer other;
        CHECK(viewer_connect(&other, argv[1]), "second viewer");
        for (auto type : {XWM_MSG_SEL_INCOMING, XWM_MSG_PSEL_INCOMING})
            viewer_send(&other, type, list.data(), (uint32_t)list.size());

        auto handoff = [&](Viewer &from, Viewer &to, const std::string &text, auto change_owner) {
            uint64_t id      = 0;
            int      clip    = fetch_selection(from, &dd, id);
            int      primary = fetch_selection(from, nullptr, id);
            int      clips = dd.selections, primaries = d1.selections;
            change_owner();
            expect(clip, "");
            expect(primary, "");
            settle(&a);
            CHECK(dd.offer && dd.selections == clips + 1, "%s: clipboard offer count",
                  text.c_str());
            CHECK(d1.offer && d1.selections == primaries + 1, "%s: primary offer count",
                  text.c_str());

            clips     = dd.selections;
            primaries = d1.selections;
            xwm_viewer_features features{};
            viewer_send(&to, XWM_MSG_VIEWER_FEATURES, &features, sizeof(features));
            clip = fetch_selection(to, &dd, id);
            send_reply(to, true, id, text + " clipboard");
            expect(clip, text + " clipboard");
            primary = fetch_selection(to, nullptr, id);
            send_reply(to, false, id, text + " primary");
            expect(primary, text + " primary");
            settle(&a);
            CHECK(dd.selections == clips && d1.selections == primaries,
                  "%s: unexpected offers after feature update", text.c_str());
        };
        auto take_control = [&](Viewer &target) {
            xwm_input_key key{};
            key.surface_id = a_sid;
            key.key        = KEY_A;
            key.state      = WL_KEYBOARD_KEY_STATE_PRESSED;
            viewer_send(&target, XWM_MSG_INPUT_KEY, &key, sizeof(key));
            key.state = WL_KEYBOARD_KEY_STATE_RELEASED;
            viewer_send(&target, XWM_MSG_INPUT_KEY, &key, sizeof(key));
        };
        handoff(v, other, "second", [&] { take_control(other); });
        handoff(other, v, "first", [&] { viewer_close(&other); });

        Viewer empty;
        CHECK(viewer_connect(&empty, argv[1]), "empty viewer");
        take_control(empty);
        settle(&a);
        CHECK(!dd.offer && !d1.offer, "empty viewer did not clear both selections");
        viewer_close(&empty);
        settle(&a);
        wl_data_device_release(device);
    }

    // 11. With no viewer left there's no real selection
    uint64_t last_id = 0;
    int      last    = receive(last_id);
    viewer_close(&v);
    expect(last, "");
    settle(&a);
    CHECK(!d1.offer, "step 11: selection still offered with no viewer");

    app_close(&a);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
