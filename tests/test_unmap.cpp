// Exercise the same wl_surface and xdg_toplevel through an unmap and remap.
#define TEST_NAME "test_unmap"
#include "harness.hpp"
#include "../common/frame_codec.hpp"

#include <map>

struct Updates {
    std::vector<uint32_t>        added, removed;
    std::map<uint32_t, uint32_t> pixels;
    bool empty() const { return added.empty() && removed.empty() && pixels.empty(); }
};

// Each mapping must start with an independently decodable image.
static Updates collect(Viewer &v, App &app)
{
    Updates updates;
    Msg     m;
    while (viewer_next(&v, &app, &m, 150)) {
        if (m.type == XWM_MSG_SURFACE_NEW)
            updates.added.push_back(payload<xwm_surface_new>(m).surface_id);
        if (m.type == XWM_MSG_SURFACE_DEL)
            updates.removed.push_back(payload<xwm_surface_del>(m).surface_id);
        if (m.type != XWM_MSG_FRAME) continue;
        auto            id = payload<xwm_frame>(m).surface_id;
        xwm_framebuffer fb;
        if (!xwm_apply_frame(fb, m.data.data(), m.data.size(), nullptr) || fb.pixels.size() < 4) {
            CHECK(false, "invalid initial frame for %u", id);
            continue;
        }
        uint32_t pixel;
        memcpy(&pixel, fb.pixels.data(), sizeof(pixel));
        CHECK(updates.pixels.emplace(id, pixel).second, "duplicate frame for %u", id);
    }
    return updates;
}

static void done(void *, wl_callback *cb, uint32_t) { wl_callback_destroy(cb); }
static const wl_callback_listener listener = {done};

int main(int argc, char **argv)
{
    App    app;
    Viewer first, late;
    if (argc < 2 || !viewer_connect(&first, argv[1]) || !app_open(&app)) return 1;
    Toplevel t;
    if (!map_toplevel(&app, &t, 32, 32, "unmap")) return 1;
    auto initial = collect(first, app);
    if (initial.added.size() != 1) return 1;
    const auto top = initial.added.front();
    CHECK(initial.pixels[top] == 0xff336699, "missing initial image");

    wl_callback_add_listener(wl_surface_frame(t.surf), &listener, nullptr);
    wl_surface_commit(t.surf);
    CHECK(collect(first, app).empty(), "callback-only commit changed the window");
    CHECK(viewer_connect(&late, argv[1]), "connect while mapped");
    CHECK(collect(late, app).pixels[top] == 0xff336699, "callback-only commit lost the image");
    viewer_close(&late);

    auto *child      = wl_compositor_create_surface(app.comp);
    auto *subsurface = wl_subcompositor_get_subsurface(app.sub, child, t.surf);
    wl_surface_attach(child, make_buffer(&app, 8, 8, 0xff00ff00), 0, 0);
    wl_surface_commit(child);
    wl_surface_commit(t.surf);
    auto sub = collect(first, app);
    if (sub.added.size() != 1) return 1;
    const auto kid = sub.added.front();

    // A synchronized null attachment takes effect with the parent.
    wl_surface_attach(child, nullptr, 0, 0);
    wl_surface_commit(child);
    CHECK(collect(first, app).empty(), "child disappeared before parent commit");
    wl_surface_commit(t.surf);
    CHECK(collect(first, app).removed == std::vector<uint32_t>{kid}, "child did not unmap");
    wl_surface_attach(child, make_buffer(&app, 8, 8, 0xff112233), 0, 0);
    wl_surface_commit(child);
    wl_surface_commit(t.surf);
    CHECK(collect(first, app).added == std::vector<uint32_t>{kid}, "child did not remap");

    const auto serial = t.configured_serial;
    wl_surface_attach(t.surf, nullptr, 0, 0);
    wl_surface_commit(t.surf);
    auto hidden = collect(first, app);
    CHECK(hidden.removed == std::vector<uint32_t>({kid, top}),
          "expected child then parent removal");
    CHECK(t.configured_serial == serial, "configure on unmap");
    CHECK(viewer_connect(&late, argv[1]), "connect while unmapped");
    CHECK(collect(late, app).empty(), "late viewer received hidden content");

    // The harness acknowledges the new configure.
    wl_surface_commit(t.surf);
    wl_display_roundtrip(app.dpy);
    CHECK(t.configured_serial != serial, "no fresh configure after unmap");
    wl_surface_attach(t.surf, make_buffer(&app, 32, 32, 0xffabcdef), 0, 0);
    wl_surface_commit(t.surf);
    for (auto *v : {&first, &late}) {
        auto remap = collect(*v, app);
        CHECK(remap.added == std::vector<uint32_t>({top, kid}) && remap.removed.empty(),
              "expected one announcement per surface, parent first");
        CHECK(remap.pixels[top] == 0xffabcdef && remap.pixels[kid] == 0xff112233,
              "incorrect remap pixels");
    }
    // A desynchronized child can update while hidden, but it cannot show
    // itself. A synchronized detach on the remap must win over that update.
    wl_surface_attach(t.surf, nullptr, 0, 0);
    wl_surface_commit(t.surf);
    wl_subsurface_set_desync(subsurface);
    wl_surface_attach(child, make_buffer(&app, 8, 8, 0xff445566), 0, 0);
    wl_surface_commit(child);
    auto again = collect(first, app);
    CHECK(again.added.empty() && again.pixels.empty(), "child appeared over a hidden parent");
    wl_surface_commit(t.surf);
    wl_display_roundtrip(app.dpy);
    wl_subsurface_set_sync(subsurface);
    wl_surface_attach(child, nullptr, 0, 0);
    wl_surface_commit(child);
    wl_surface_attach(t.surf, make_buffer(&app, 32, 32, 0xff123456), 0, 0);
    wl_surface_commit(t.surf);
    auto last = collect(first, app);
    CHECK(last.added == std::vector<uint32_t>{top} && last.pixels.size() == 1 &&
              last.pixels[top] == 0xff123456,
          "cached detach did not suppress the old child");

    // The previous mapping's configure cannot authorize another buffer.
    wl_surface_attach(t.surf, nullptr, 0, 0);
    wl_surface_commit(t.surf);
    wl_surface_attach(t.surf, make_buffer(&app, 32, 32, 0xffffffff), 0, 0);
    wl_surface_commit(t.surf);
    CHECK(app_protocol_error(&app, &xdg_surface_interface, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER),
          "remapped before configure");
    app_close(&app);
    viewer_close(&first);
    viewer_close(&late);
    if (failures) return 1;
    printf("test_unmap: OK\n");
    return 0;
}
