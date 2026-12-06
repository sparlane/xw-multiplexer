/*
 * test_presentation: wp_presentation feedback.
 *
 *  1. The clock is CLOCK_MONOTONIC.
 *  2. Content committed with feedback is presented at the next tick: a
 *     time close to now, a 60Hz refresh period (a viewer is attached) and
 *     a sequence number that grows from one presentation to the next.
 *  3. Content replaced by a later commit (with a buffer) before the tick
 *     is discarded; the later content is presented.
 *  4. A commit without a buffer doesn't discard the earlier feedback: both
 *     are presented.
 *  5. Feedback for a surface destroyed before the tick is discarded.
 *
 * Usage: WAYLAND_DISPLAY=<sock> test_presentation <viewer-socket-path>
 */
#define TEST_NAME "test_presentation"
#include "harness.hpp"
// The generated header's request function wp_presentation_feedback() hides
// the struct of the same name (-Wshadow); say `struct` where it matters.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#include "../presentation-time-client.h"
#pragma GCC diagnostic pop

struct Feedback {
    bool     presented = false, discarded = false;
    uint64_t sec = 0, seq = 0;
    uint32_t nsec = 0, refresh = 0;
};

static void fb_sync_output(void *, struct wp_presentation_feedback *, wl_output *) {}
static void fb_presented(void *data, struct wp_presentation_feedback *fb, uint32_t sec_hi,
                         uint32_t sec_lo, uint32_t nsec, uint32_t refresh, uint32_t seq_hi,
                         uint32_t seq_lo, uint32_t)
{
    auto *f      = (Feedback *)data;
    f->presented = true;
    f->sec       = (uint64_t)sec_hi << 32 | sec_lo;
    f->nsec      = nsec;
    f->refresh   = refresh;
    f->seq       = (uint64_t)seq_hi << 32 | seq_lo;
    wp_presentation_feedback_destroy(fb);
}
static void fb_discarded(void *data, struct wp_presentation_feedback *fb)
{
    ((Feedback *)data)->discarded = true;
    wp_presentation_feedback_destroy(fb);
}
static const wp_presentation_feedback_listener fb_listener = {fb_sync_output, fb_presented,
                                                              fb_discarded};

static wp_presentation *pres     = nullptr;
static uint32_t         clock_id = UINT32_MAX;
static void             pres_clock(void *, wp_presentation *, uint32_t id) { clock_id = id; }
static const wp_presentation_listener pres_listener = {pres_clock};

static void reg_global(void *, wl_registry *r, uint32_t name, const char *iface, uint32_t)
{
    if (!strcmp(iface, wp_presentation_interface.name)) {
        pres = (wp_presentation *)wl_registry_bind(r, name, &wp_presentation_interface, 1);
        wp_presentation_add_listener(pres, &pres_listener, nullptr);
    }
}
static void                       reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_listener = {reg_global, reg_remove};

static void request(wl_surface *s, Feedback *f)
{
    *f = Feedback{};
    wp_presentation_feedback_add_listener(wp_presentation_feedback(pres, s), &fb_listener, f);
}

static bool wait_for(App *a, const std::function<bool()> &done, int ms)
{
    long deadline = now_ms() + ms;
    while (!done()) {
        if (now_ms() > deadline) return false;
        wl_display_flush(a->dpy);
        pollfd pfd{wl_display_get_fd(a->dpy), POLLIN, 0};
        if (poll(&pfd, 1, 20) > 0 && wl_display_dispatch(a->dpy) < 0) return false;
    }
    return true;
}

static bool settled(const Feedback &f) { return f.presented || f.discarded; }

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    Viewer v; // attached, so frames tick at 60Hz
    CHECK(viewer_connect(&v, argv[1]), "viewer connect");
    App a;
    if (!app_open(&a)) {
        fprintf(stderr, TEST_NAME ": can't connect the app\n");
        return 1;
    }
    wl_registry *reg = wl_display_get_registry(a.dpy);
    wl_registry_add_listener(reg, &reg_listener, nullptr);
    wl_display_roundtrip(a.dpy);
    wl_display_roundtrip(a.dpy);
    if (!pres) {
        fprintf(stderr, TEST_NAME ": FAIL: no wp_presentation global\n");
        return 1;
    }

    // 1.
    CHECK(clock_id == CLOCK_MONOTONIC, "clock_id %u, want CLOCK_MONOTONIC", clock_id);

    Toplevel t;
    CHECK(map_toplevel(&a, &t, 32, 32, "presentation"), "toplevel");
    wl_display_roundtrip(a.dpy);

    // 2.
    Feedback f1, f2;
    request(t.surf, &f1);
    wl_surface_attach(t.surf, make_buffer(&a, 32, 32, 0xff112233), 0, 0);
    wl_surface_damage(t.surf, 0, 0, 32, 32);
    wl_surface_commit(t.surf);
    CHECK(wait_for(&a, [&] { return settled(f1); }, 2000), "no feedback");
    CHECK(f1.presented, "content not presented");
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const double age = (double)ts.tv_sec - (double)f1.sec + (ts.tv_nsec - (double)f1.nsec) / 1e9;
    CHECK(age >= 0 && age < 1.0, "presented %.3f s from now", age);
    CHECK(f1.refresh == 1000000000u / 60, "refresh %u ns, want 60Hz", f1.refresh);
    CHECK(f1.seq > 0, "sequence 0");

    request(t.surf, &f2);
    wl_surface_attach(t.surf, make_buffer(&a, 32, 32, 0xff445566), 0, 0);
    wl_surface_damage(t.surf, 0, 0, 32, 32);
    wl_surface_commit(t.surf);
    CHECK(wait_for(&a, [&] { return settled(f2); }, 2000) && f2.presented, "second not presented");
    CHECK(f2.seq > f1.seq, "sequence %llu after %llu", (unsigned long long)f2.seq,
          (unsigned long long)f1.seq);

    // 3. Two commits with buffers before a tick (sent together)
    Feedback old_fb, new_fb;
    request(t.surf, &old_fb);
    wl_surface_attach(t.surf, make_buffer(&a, 32, 32, 0xff778899), 0, 0);
    wl_surface_damage(t.surf, 0, 0, 32, 32);
    wl_surface_commit(t.surf);
    request(t.surf, &new_fb);
    wl_surface_attach(t.surf, make_buffer(&a, 32, 32, 0xffaabbcc), 0, 0);
    wl_surface_damage(t.surf, 0, 0, 32, 32);
    wl_surface_commit(t.surf);
    CHECK(wait_for(&a, [&] { return settled(old_fb) && settled(new_fb); }, 2000), "no feedback");
    CHECK(old_fb.discarded, "replaced content not discarded");
    CHECK(new_fb.presented, "replacing content not presented");

    // 4. A commit without a buffer keeps the earlier content's feedback
    Feedback with_buf, without_buf;
    request(t.surf, &with_buf);
    wl_surface_attach(t.surf, make_buffer(&a, 32, 32, 0xffddeeff), 0, 0);
    wl_surface_damage(t.surf, 0, 0, 32, 32);
    wl_surface_commit(t.surf);
    request(t.surf, &without_buf);
    wl_surface_commit(t.surf);
    CHECK(wait_for(
              &a, [&] { return settled(with_buf) && settled(without_buf); }, 2000),
          "no feedback");
    CHECK(with_buf.presented && without_buf.presented,
          "commit without a buffer: presented %d/%d, discarded %d/%d", with_buf.presented,
          without_buf.presented, with_buf.discarded, without_buf.discarded);

    // 5. Surface destroyed before the tick
    wl_surface *s2 = wl_compositor_create_surface(a.comp);
    Feedback    gone;
    request(s2, &gone);
    wl_surface_attach(s2, make_buffer(&a, 8, 8, 0xff000000), 0, 0);
    wl_surface_commit(s2);
    wl_surface_destroy(s2);
    CHECK(wait_for(&a, [&] { return settled(gone); }, 2000), "no feedback for destroyed surface");
    CHECK(gone.discarded, "feedback for a destroyed surface not discarded");

    app_close(&a);
    viewer_close(&v);
    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
