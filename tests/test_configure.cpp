// Run the viewer against the nested compositor. Objects created from wm_base
// inherit its queue, so we can hold configure events across a real round trip
// while continuing to deliver frames, without timing assumptions.
#include "../viewer/display.hpp"
#include "../viewer/display_impl.hpp"
#include <cstdio>
#include <unistd.h>

static void deliver(ViewerDisplayImpl *impl, xwm_msg_type type, const void *data, size_t len)
{
    const auto          *p = static_cast<const uint8_t *>(data);
    std::vector<uint8_t> payload(p, p + len);
    display_apply_message(impl, {uint32_t(type), uint32_t(len)}, payload);
}

int main()
{
    alarm(15);
    ViewerDisplay viewer;
    g_assert_true(viewer.init());
    auto *impl = viewer.impl_;
    // Exercise negotiation and window updates through the same dispatch path.
    xwm_hello hello{XWM_PROTOCOL_VERSION, "configure", XWM_PROTOCOL_MIN_VERSION};
    deliver(impl, XWM_MSG_HELLO, &hello, sizeof(hello));
    g_assert_cmpuint(impl->protocol_version, ==, XWM_PROTOCOL_VERSION);
    xwm_surface_new truncated{};
    deliver(impl, XWM_MSG_SURFACE_NEW, &truncated, sizeof(truncated) - 1);
    g_assert_true(impl->surfaces.empty());

    auto *queue = wl_display_create_queue(impl->display);
    auto *wm    = reinterpret_cast<wl_proxy *>(impl->wm_base);
    wl_proxy_set_queue(wm, queue);
    auto sync_display = [&] { g_assert_cmpint(wl_display_roundtrip(impl->display), >=, 0); };
    auto configure    = [&] {
        g_assert_cmpint(wl_display_dispatch_queue_pending(impl->display, queue), >=, 0);
        sync_display();
    };
    auto create = [&] {
        xwm_surface_new sn{1, 2, 2, WL_SHM_FORMAT_ARGB8888, XWM_SURFACE_ROLE_TOPLEVEL};
        deliver(impl, XWM_MSG_SURFACE_NEW, &sn, sizeof(sn));
        sync_display();
        auto *vs = impl->surfaces.at(1);
        g_assert_false(vs->configured);
        return vs;
    };
    auto destroy = [&] {
        xwm_surface_del del{1};
        deliver(impl, XWM_MSG_SURFACE_DEL, &del, sizeof(del));
        g_assert_true(impl->surfaces.empty());
        g_assert_true(impl->framebuffers.empty());
    };
    uint32_t pixels[4]{};
    auto     frame = [&](uint32_t color, bool partial = false) {
        pixels[0] = color;
        std::vector<xwm_rect> rects;
        if (partial)
            rects.push_back({0, 0, 1, 1});
        else
            pixels[1] = pixels[2] = pixels[3] = color;
        std::vector<uint8_t> payload;
        g_assert_true(xwm_encode_frame(payload, 0, 1, 2, 2, WL_SHM_FORMAT_ARGB8888, 2,
                                           reinterpret_cast<const uint8_t *>(pixels), rects, {}));
        deliver(impl, XWM_MSG_FRAME, payload.data(), payload.size());
    };
    auto expect_image = [&](ViewerSurface *vs) {
        g_assert_true(vs->configured);
        g_assert_cmpuint(vs->buffer_scale, ==, 2);
        g_assert_cmpuint(vs->bufs.bufs.size(), ==, 1);
        const auto &buf = vs->bufs.bufs.back();
        g_assert_true(buf->busy); // outer compositor holds the attached buffer
        g_assert_cmpmem(buf->data, buf->size, pixels, sizeof(pixels));
    };

    auto *vs = create();
    frame(0xff111111);
    frame(0xff222222);
    frame(0xff333333, true);
    sync_display();
    g_assert_true(vs->bufs.bufs.empty());
    configure();
    expect_image(vs);

    // Draw the hidden update only after the replacement role is ready,
    // even if the server sends no more frames after the window is shown.
    vs_hide(impl, vs);
    sync_display();
    g_assert_false(vs->bufs.bufs.front()->busy); // null commit released the hidden image
    frame(0xffabcdef);
    vs_show(impl, vs);
    sync_display();
    g_assert_false(vs->configured);
    display_redraw_surface(impl, vs->id);
    g_assert_cmpuint(vs->bufs.bufs.size(), ==, 1);
    configure();
    expect_image(vs); // reused the released buffer after configure
    destroy();

    // Discard the old role's queued configure. The replacement must wait
    // for its own configure and use damage received while hidden or waiting.
    vs = create();
    frame(0xff444444);
    vs_hide(impl, vs);
    frame(0xff555555);
    configure();
    g_assert_true(vs->bufs.bufs.empty());
    vs_show(impl, vs);
    sync_display();
    frame(0xff666666, true);
    g_assert_true(vs->bufs.bufs.empty());
    configure();
    expect_image(vs);
    destroy();

    create();
    frame(0xff777777);
    destroy();
    configure();
    g_assert_true(impl->surfaces.empty());
    wl_proxy_set_queue(wm, nullptr);
    wl_event_queue_destroy(queue);
    puts("test_configure: OK");
}
