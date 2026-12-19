/*
 * test_frame_codec: unit test for common/frame_codec.cpp (no server).
 *
 * - Round trip: random surfaces and random damage sets, encoded with
 *   compression on, off and capped, applied to a framebuffer that already
 *   holds the previous image; the result must equal the new image exactly.
 * - Flat content is actually compressed; noise falls back to RAW.
 * - Malformed or inapplicable payloads are rejected and leave the
 *   framebuffer untouched.
 */
#include "../common/frame_codec.hpp"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

static int failures = 0;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

static uint32_t rng_state = 12345;
static uint32_t rnd()
{
    rng_state = rng_state * 1103515245u + 12345u;
    return rng_state >> 8;
}

// noisy: random pixels; otherwise a few flat colours (compressible).
static void paint(std::vector<uint8_t> &px, uint32_t w, uint32_t h, const xwm_rect &r, bool noisy)
{
    uint32_t flat = 0xFF000000u | (rnd() & 0xFFFFFF);
    for (uint32_t y = r.y; y < (uint32_t)r.y + r.h; ++y)
        for (uint32_t x = r.x; x < (uint32_t)r.x + r.w; ++x) {
            uint32_t c = noisy ? (0xFF000000u | rnd()) : flat;
            memcpy(&px[((size_t)y * w + x) * 4], &c, 4);
        }
    (void)h;
}

static xwm_rect random_rect(uint32_t w, uint32_t h)
{
    uint16_t x  = (uint16_t)(rnd() % w);
    uint16_t y  = (uint16_t)(rnd() % h);
    uint16_t rw = (uint16_t)(1 + rnd() % (w - x));
    uint16_t rh = (uint16_t)(1 + rnd() % (h - y));
    return {x, y, rw, rh};
}

static bool apply_msg(xwm_framebuffer &fb, const std::vector<uint8_t> &msg,
                      std::vector<xwm_rect> *rects = nullptr, const char **err = nullptr)
{
    return xwm_apply_frame(fb, msg.data(), msg.size(), rects, err);
}

static void test_round_trips()
{
    const xwm_encode_options variants[] = {
        {},                                        // default: compress up to 1 MiB
        {false, 1, 1u << 20, 64u << 10, 1.5},      // never compress
        {true, 1, 4096, 1024, 1.5},                // tiny cap: big updates go raw
        {true, 6, 1u << 30, 512, 100.0},           // demanding sample ratio
        {true, 1, 1u << 20, 64u << 10, 1.5, true}, // zstd
        {true, 1, 4096, 1024, 1.5, true, 3},       // zstd, tiny cap
        {true, 1, 1u << 30, 512, 100.0, true, -1}, // zstd, demanding sample ratio
    };
    const int nvariants = sizeof(variants) / sizeof(variants[0]);
    int       frames    = 0;
    for (int iter = 0; iter < 280; ++iter) {
        const xwm_encode_options &opt = variants[iter % nvariants];
        uint32_t                  w = 1 + rnd() % 300, h = 1 + rnd() % 200;
        bool                      noisy = (iter % 3) == 0;

        std::vector<uint8_t> img((size_t)w * h * 4);
        paint(img, w, h, {0, 0, (uint16_t)w, (uint16_t)h}, noisy);

        std::vector<uint8_t> msg;
        xwm_framebuffer      fb;
        xwm_encode_frame(msg, 0, 7, w, h, 1, 1, img.data(), {}, opt);
        std::vector<xwm_rect> got;
        CHECK(apply_msg(fb, msg, &got), "full frame %ux%u rejected", w, h);
        CHECK(got.empty(), "full frame reported rects");
        CHECK(fb.pixels == img, "full frame %ux%u mismatch", w, h);
        frames++;

        // A few damage updates on top.
        for (int step = 0; step < 5; ++step) {
            std::vector<xwm_rect> rects;
            int                   n = 1 + rnd() % 6;
            for (int i = 0; i < n; ++i) {
                xwm_rect r = random_rect(w, h);
                paint(img, w, h, r, noisy);
                rects.push_back(r);
            }
            xwm_encode_frame(msg, 8, 7, w, h, 1, 1, img.data(), rects, opt);
            const char *err = nullptr;
            CHECK(xwm_apply_frame(fb, msg.data() + 8, msg.size() - 8, &got, &err),
                  "rect update rejected: %s", err ? err : "?");
            CHECK(got.size() == rects.size(), "rect count %zu != %zu", got.size(), rects.size());
            CHECK(fb.pixels == img, "after rect update %ux%u step %d mismatch", w, h, step);
            frames++;
        }
    }
    printf("  round trips: %d frames\n", frames);
}

static void test_compression_choice()
{
    const uint32_t       w = 200, h = 100;
    std::vector<uint8_t> flat((size_t)w * h * 4);
    paint(flat, w, h, {0, 0, w, h}, false);
    std::vector<uint8_t> msg;
    xwm_frame            fr;

    xwm_encode_frame(msg, 0, 1, w, h, 1, 1, flat.data(), {}, {});
    memcpy(&fr, msg.data(), sizeof(fr));
    CHECK(fr.encoding == XWM_ENC_ZLIB, "flat frame not compressed");
    CHECK(fr.pixel_data_bytes * 50 < w * h * 4, "flat frame compressed only to %u bytes",
          fr.pixel_data_bytes);

    // Noise larger than two trial samples: the sample barely shrinks, so the
    // encoder gives up early and sends RAW.
    const uint32_t       nw = 320, nh = 240;
    std::vector<uint8_t> big_noise((size_t)nw * nh * 4);
    paint(big_noise, nw, nh, {0, 0, nw, nh}, true);
    xwm_encode_frame(msg, 0, 1, nw, nh, 1, 1, big_noise.data(), {}, {});
    memcpy(&fr, msg.data(), sizeof(fr));
    CHECK(fr.encoding == XWM_ENC_RAW, "noise frame should fall back to RAW");

    xwm_encode_options off;
    off.compress = false;
    xwm_encode_frame(msg, 0, 1, w, h, 1, 1, flat.data(), {}, off);
    memcpy(&fr, msg.data(), sizeof(fr));
    CHECK(fr.encoding == XWM_ENC_RAW, "compress=false still compressed");

    xwm_encode_options capped;
    capped.compress_max_bytes = 1000;
    xwm_encode_frame(msg, 0, 1, w, h, 1, 1, flat.data(), {}, capped);
    memcpy(&fr, msg.data(), sizeof(fr));
    CHECK(fr.encoding == XWM_ENC_RAW, "update above compress_max_bytes was compressed");
    xwm_encode_frame(msg, 0, 1, w, h, 1, 1, flat.data(), {{0, 0, 10, 10}}, capped);
    memcpy(&fr, msg.data(), sizeof(fr));
    CHECK(fr.encoding == XWM_ENC_ZLIB, "small update under the cap not compressed");

    xwm_encode_options zstd;
    zstd.zstd = true;
    xwm_encode_frame(msg, 0, 1, w, h, 1, 1, flat.data(), {}, zstd);
    memcpy(&fr, msg.data(), sizeof(fr));
    CHECK(fr.encoding == XWM_ENC_ZSTD, "flat frame not zstd-compressed");
    CHECK(fr.pixel_data_bytes * 50 < w * h * 4, "flat frame zstd-compressed only to %u bytes",
          fr.pixel_data_bytes);
    xwm_encode_frame(msg, 0, 1, nw, nh, 1, 1, big_noise.data(), {}, zstd);
    memcpy(&fr, msg.data(), sizeof(fr));
    CHECK(fr.encoding == XWM_ENC_RAW, "noise frame should fall back to RAW with zstd too");
}

static void test_rejects()
{
    const uint32_t       w = 64, h = 32;
    std::vector<uint8_t> img((size_t)w * h * 4);
    paint(img, w, h, {0, 0, w, h}, false);
    xwm_framebuffer      fb;
    std::vector<uint8_t> full;
    xwm_encode_frame(full, 0, 3, w, h, 1, 1, img.data(), {}, {});
    CHECK(apply_msg(fb, full), "baseline full frame rejected");
    const xwm_framebuffer before = fb;

    std::vector<uint8_t> upd;
    xwm_encode_frame(upd, 0, 3, w, h, 1, 1, img.data(), {{4, 4, 8, 8}}, {});

    auto expect_reject = [&](const char *what, std::vector<uint8_t> m, xwm_framebuffer target) {
        xwm_framebuffer copy = target;
        const char     *err  = nullptr;
        bool            ok   = xwm_apply_frame(target, m.data(), m.size(), nullptr, &err);
        CHECK(!ok, "%s: accepted", what);
        CHECK(!ok && err != nullptr, "%s: no error message", what);
        CHECK(target.pixels == copy.pixels && target.width == copy.width &&
                  target.height == copy.height,
              "%s: framebuffer modified", what);
    };
    auto hdr_of = [](std::vector<uint8_t> &m) { return reinterpret_cast<xwm_frame *>(m.data()); };

    for (size_t cut :
         {(size_t)0, (size_t)10, sizeof(xwm_frame), sizeof(xwm_frame) + 4, upd.size() - 1})
        expect_reject("truncated", std::vector<uint8_t>(upd.begin(), upd.begin() + cut), fb);

    // Rect update against an empty / differently sized / other-format framebuffer.
    expect_reject("rect update with no framebuffer", upd, xwm_framebuffer{});
    {
        std::vector<uint8_t> m;
        xwm_encode_frame(m, 0, 3, w, h + 1, 1, 1,
                         std::vector<uint8_t>((size_t)w * (h + 1) * 4).data(), {{0, 0, 1, 1}}, {});
        expect_reject("rect update with size mismatch", m, fb);
        std::vector<uint8_t> m2 = upd;
        hdr_of(m2)->format      = 0;
        expect_reject("rect update with format mismatch", m2, fb);
    }
    {
        std::vector<uint8_t> m = upd;
        xwm_rect             r{60, 4, 8, 8}; // x + w > width
        memcpy(m.data() + sizeof(xwm_frame), &r, sizeof(r));
        expect_reject("rect outside surface", m, fb);
        xwm_rect z{4, 4, 0, 8};
        memcpy(m.data() + sizeof(xwm_frame), &z, sizeof(z));
        expect_reject("zero-width rect", m, fb);
    }
    {
        std::vector<uint8_t> m = full;
        hdr_of(m)->encoding    = 9;
        expect_reject("unknown encoding", m, fb);
        m                = full;
        hdr_of(m)->width = 0;
        expect_reject("zero width", m, fb);
        m                = full;
        hdr_of(m)->width = 100000;
        expect_reject("huge width", m, fb);
        m                 = full;
        hdr_of(m)->width  = 16384; // each dimension allowed, the area is not
        hdr_of(m)->height = 16384;
        expect_reject("area over the pixel cap", m, fb);
        m                    = upd;
        hdr_of(m)->num_rects = 0xFFFFFFFFu;
        expect_reject("absurd rect count", m, fb);
    }
    {
        xwm_encode_options raw;
        raw.compress = false;
        std::vector<uint8_t> m;
        xwm_encode_frame(m, 0, 3, w, h, 1, 1, img.data(), {}, raw);
        hdr_of(m)->pixel_data_bytes -= 4;
        expect_reject("raw size mismatch", m, fb);
    }
    {
        std::vector<uint8_t> m = full; // ZLIB
        CHECK(hdr_of(m)->encoding == XWM_ENC_ZLIB, "expected a compressed baseline");
        m[sizeof(xwm_frame) + 2] ^= 0xFF;
        m[sizeof(xwm_frame) + 3] ^= 0xFF;
        expect_reject("corrupt zlib", m, fb);
        // a few bytes can't inflate to 4096x4096 pixels: refused before allocating
        m                 = full;
        hdr_of(m)->width  = 4096;
        hdr_of(m)->height = 4096;
        expect_reject("zlib data too short for its frame", m, fb);
        xwm_framebuffer scratch;
        const char     *err = nullptr;
        xwm_apply_frame(scratch, m.data(), m.size(), nullptr, &err);
        CHECK(err && strstr(err, "too short"), "short zlib data not refused up front (%s)",
              err ? err : "accepted");
    }
    {
        xwm_encode_options zo;
        zo.zstd = true;
        std::vector<uint8_t> z;
        xwm_encode_frame(z, 0, 3, w, h, 1, 1, img.data(), {}, zo);
        CHECK(hdr_of(z)->encoding == XWM_ENC_ZSTD, "expected a zstd frame");
        xwm_framebuffer zfb;
        CHECK(apply_msg(zfb, z) && zfb.pixels == img, "zstd frame didn't round-trip");
        std::vector<uint8_t> m = z;
        m[m.size() - 6] ^= 0x5A; // corrupt the data: the checksum catches it
        expect_reject("corrupt zstd", m, fb);
        // The frame's content size doesn't match the surface: refused
        m                 = z;
        hdr_of(m)->height = h / 2;
        expect_reject("zstd content size mismatch", m, fb);
        m                 = z;
        hdr_of(m)->width  = 4096;
        hdr_of(m)->height = 4096;
        expect_reject("zstd frame too short for 4096x4096", m, fb);
        m = z;
        m[sizeof(xwm_frame)] ^= 0xFF; // not a zstd frame
        expect_reject("bad zstd magic", m, fb);
    }
    CHECK(fb.pixels == before.pixels, "framebuffer changed by rejected frames");

    // Buffer scale: out-of-range values are rejected; a rect update must match
    // the framebuffer's scale; a full frame sets it.
    {
        std::vector<uint8_t> m  = full;
        hdr_of(m)->buffer_scale = 0;
        expect_reject("buffer scale 0", m, fb);
        hdr_of(m)->buffer_scale = XWM_MAX_BUFFER_SCALE + 1;
        expect_reject("buffer scale too large", m, fb);
        m                       = upd;
        hdr_of(m)->buffer_scale = 2;
        expect_reject("rect update with a different scale", m, fb);
        xwm_framebuffer scaled;
        xwm_encode_frame(m, 0, 3, w, h, 1, 2, img.data(), {}, {});
        CHECK(apply_msg(scaled, m) && scaled.scale == 2, "full frame did not set scale 2");
        xwm_encode_frame(m, 0, 3, w, h, 1, 2, img.data(), {{4, 4, 8, 8}}, {});
        CHECK(apply_msg(scaled, m), "rect update at matching scale 2 rejected");
    }

    // The alias XWM_ENC_DIRTY is accepted like ZLIB.
    std::vector<uint8_t> alias = upd;
    hdr_of(alias)->encoding    = XWM_ENC_DIRTY;
    CHECK(apply_msg(fb, alias), "XWM_ENC_DIRTY alias rejected");
}

static void test_limits()
{
    constexpr size_t budget = XWM_MAX_VIEWER_PAYLOAD - sizeof(xwm_frame) - 2 * sizeof(xwm_rect);
    CHECK(xwm_frame_fits(2, budget - 1), "one byte below limit");
    CHECK(xwm_frame_fits(2, budget), "exact payload limit");
    CHECK(!xwm_frame_fits(2, budget + 1), "one byte above limit");
    CHECK(!xwm_frame_fits(3, budget), "extra rectangle metadata");
    CHECK(!xwm_frame_fits(SIZE_MAX, 0), "rectangle count overflow");

    std::vector<uint8_t>  image(XWM_MAX_VIEWER_PAYLOAD, 12), msg;
    std::vector<xwm_rect> rects{{0, 0, 4096, 4095}, {0, 4095, 4084, 1}};
    xwm_encode_options    opt{};
    opt.compress        = false;
    const size_t prefix = sizeof(xwm_msg_header);
    CHECK(xwm_encode_frame(msg, prefix, 1, 4096, 4096, 1, 1, image.data(), rects, opt) &&
              msg.size() == prefix + XWM_MAX_VIEWER_PAYLOAD,
          "outer message header counted against payload");
    xwm_framebuffer fb;
    fb.width = fb.height = 4096;
    fb.format            = 1;
    fb.pixels            = std::move(image);
    CHECK(xwm_apply_frame(fb, msg.data() + prefix, XWM_MAX_VIEWER_PAYLOAD, nullptr),
          "exact-limit packet rejected");
    msg.push_back(0);
    CHECK(!xwm_apply_frame(fb, msg.data() + prefix, XWM_MAX_VIEWER_PAYLOAD + 1, nullptr),
          "oversized payload accepted");
    ++rects.back().w;
    CHECK(!xwm_encode_frame(msg, prefix, 1, 4096, 4096, 1, 1, fb.pixels.data(), rects, opt) &&
              msg.empty(),
          "oversized rect update encoded");
    CHECK(!xwm_encode_frame(msg, prefix, 1, 4096, 4096, 1, 1, fb.pixels.data(), {}, opt),
          "oversized full frame encoded");
}

static void test_bands()
{
    constexpr uint32_t   w = 128, h = 64;
    std::vector<uint8_t> pixels((size_t)w * h * 4, 9);
    std::vector<uint8_t> msg;
    xwm_framebuffer      fb;
    xwm_encode_frame(msg, 0, 3, 1, 1, 1, 1, pixels.data(), {}, {});
    CHECK(apply_msg(fb, msg), "baseline");
    auto band = [&](uint16_t y, bool zstd) {
        xwm_encode_options opt{};
        opt.band = true;
        opt.zstd = zstd;
        CHECK(xwm_encode_frame(msg, 0, 3, w, h, 1, 2, pixels.data(), {{0, y, w, h / 2}}, opt),
              "encode band");
    };
    band(h / 2, true);
    CHECK(!apply_msg(fb, msg), "accepted last band first");
    band(0, false);
    CHECK(apply_msg(fb, msg) && !fb.bands.empty() && fb.width == 1 && fb.pixels.size() == 4,
          "first band replaced previous image");
    band(1, true);
    CHECK(!apply_msg(fb, msg), "overlapping band");
    pixels[0] = 5;
    band(0, false);
    CHECK(apply_msg(fb, msg), "restart at row zero");
    band(h / 2, true);
    std::vector<xwm_rect> damage;
    CHECK(apply_msg(fb, msg, &damage) && fb.bands.empty() && fb.pixels == pixels && fb.width == w &&
              fb.height == h && fb.scale == 2 && damage.empty(),
          "last band didn't present the entire replacement");
}

int main()
{
    test_limits();
    test_bands();
    test_round_trips();
    test_compression_choice();
    test_rejects();
    if (failures) {
        fprintf(stderr, "test_frame_codec: FAIL (%d checks)\n", failures);
        return 1;
    }
    printf("test_frame_codec: OK\n");
    return 0;
}
