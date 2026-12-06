#include "frame_codec.hpp"
#include <string.h>
#include <zlib.h>
#include <zstd.h>

// Largest surface either side will handle (matches the viewer's limit), and a
// cap on its area so one frame can't demand more than 256 MiB of pixels.
static constexpr uint32_t MAX_DIMENSION = 16384;
static constexpr uint64_t MAX_PIXELS    = (uint64_t)64 * 1024 * 1024;

static size_t covered_bytes(uint32_t width, uint32_t height, const std::vector<xwm_rect> &rects)
{
    if (rects.empty()) return (size_t)width * height * 4;
    size_t n = 0;
    for (const auto &r : rects) n += (size_t)r.w * r.h * 4;
    return n;
}

// Copy the covered pixels, tightly packed, to dst.
static void gather(uint8_t *dst, uint32_t width, uint32_t height, const uint8_t *pixels,
                   const std::vector<xwm_rect> &rects)
{
    if (rects.empty()) {
        memcpy(dst, pixels, (size_t)width * height * 4);
        return;
    }
    const size_t stride = (size_t)width * 4;
    for (const auto &r : rects) {
        const size_t row = (size_t)r.w * 4;
        for (uint32_t y = 0; y < r.h; ++y) {
            memcpy(dst, pixels + (size_t)(r.y + y) * stride + (size_t)r.x * 4, row);
            dst += row;
        }
    }
}

// Deflate src into dst (sized compressBound(n)).  Returns the compressed size,
// or 0 if compression isn't worthwhile (sample ratio too low, or no smaller).
static size_t try_deflate(uint8_t *dst, size_t dst_cap, const uint8_t *src, size_t n,
                          const xwm_encode_options &opt)
{
    z_stream zs{};
    if (deflateInit(&zs, opt.zlib_level) != Z_OK) return 0;
    zs.next_out  = dst;
    zs.avail_out = (uInt)dst_cap;

    // Trial run on a prefix: bail out early on incompressible content.
    size_t sample = n > opt.sample_bytes * 2 ? opt.sample_bytes : n;
    zs.next_in    = const_cast<uint8_t *>(src);
    zs.avail_in   = (uInt)sample;
    int rc        = deflate(&zs, sample == n ? Z_FINISH : Z_FULL_FLUSH);
    if (sample < n) {
        double ratio = zs.total_out ? (double)sample / (double)zs.total_out : 0.0;
        if (rc != Z_OK || ratio < opt.min_sample_ratio) {
            deflateEnd(&zs);
            return 0;
        }
        zs.next_in  = const_cast<uint8_t *>(src + sample);
        zs.avail_in = (uInt)(n - sample);
        rc          = deflate(&zs, Z_FINISH);
    }
    size_t out = zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END || out >= n) return 0;
    return out;
}

// Compress src into dst with zstd.  Returns the compressed size, or 0 as
// try_deflate does.
static size_t try_zstd(uint8_t *dst, size_t dst_cap, const uint8_t *src, size_t n,
                       const xwm_encode_options &opt)
{
    // One context per thread (the server encodes on the event loop and its
    // worker), freed when the thread ends.
    struct ctx_holder {
        ZSTD_CCtx *c = ZSTD_createCCtx();
        ~ctx_holder() { ZSTD_freeCCtx(c); }
    };
    static thread_local ctx_holder holder;
    ZSTD_CCtx                     *cc = holder.c;
    if (!cc) return 0;
    ZSTD_CCtx_reset(cc, ZSTD_reset_session_and_parameters);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, opt.zstd_level);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 1); // corruption is detected, as with zlib

    // Trial run on a prefix: bail out early on incompressible content.
    if (n > opt.sample_bytes * 2) {
        size_t z = ZSTD_compress2(cc, dst, dst_cap, src, opt.sample_bytes);
        if (ZSTD_isError(z) || (double)opt.sample_bytes < opt.min_sample_ratio * (double)z)
            return 0;
    }
    size_t z = ZSTD_compress2(cc, dst, dst_cap, src, n);
    if (ZSTD_isError(z) || z >= n) return 0;
    return z;
}

void xwm_encode_frame(std::vector<uint8_t> &out, size_t prefix, uint32_t surface_id, uint32_t width,
                      uint32_t height, uint32_t format, uint32_t buffer_scale,
                      const uint8_t *pixels, const std::vector<xwm_rect> &rects,
                      const xwm_encode_options &opt)
{
    const size_t raw     = covered_bytes(width, height, rects);
    const size_t hdr_len = sizeof(xwm_frame) + rects.size() * sizeof(xwm_rect);

    xwm_frame fr{};
    fr.surface_id   = surface_id;
    fr.width        = width;
    fr.height       = height;
    fr.format       = format;
    fr.num_rects    = (uint32_t)rects.size();
    fr.buffer_scale = buffer_scale;

    out.clear();
    if (opt.compress && raw > 0 && raw <= opt.compress_max_bytes) {
        std::vector<uint8_t> packed(raw);
        gather(packed.data(), width, height, pixels, rects);
        size_t cap = opt.zstd ? ZSTD_compressBound(raw) : compressBound((uLong)raw);
        out.resize(prefix + hdr_len + cap);
        uint8_t *dst = out.data() + prefix + hdr_len;
        size_t   z   = opt.zstd ? try_zstd(dst, cap, packed.data(), raw, opt)
                                : try_deflate(dst, cap, packed.data(), raw, opt);
        if (z > 0) {
            out.resize(prefix + hdr_len + z);
            fr.encoding         = opt.zstd ? XWM_ENC_ZSTD : XWM_ENC_ZLIB;
            fr.pixel_data_bytes = (uint32_t)z;
        } else {
            out.resize(prefix + hdr_len + raw);
            memcpy(out.data() + prefix + hdr_len, packed.data(), raw);
            fr.encoding         = XWM_ENC_RAW;
            fr.pixel_data_bytes = (uint32_t)raw;
        }
    } else {
        out.resize(prefix + hdr_len + raw);
        gather(out.data() + prefix + hdr_len, width, height, pixels, rects);
        fr.encoding         = XWM_ENC_RAW;
        fr.pixel_data_bytes = (uint32_t)raw;
    }
    memset(out.data(), 0, prefix);
    memcpy(out.data() + prefix, &fr, sizeof(fr));
    if (!rects.empty())
        memcpy(out.data() + prefix + sizeof(fr), rects.data(), rects.size() * sizeof(xwm_rect));
}

static bool fail(const char **error, const char *msg)
{
    if (error) *error = msg;
    return false;
}

bool xwm_apply_frame(xwm_framebuffer &fb, const uint8_t *payload, size_t len,
                     std::vector<xwm_rect> *rects_out, const char **error)
{
    if (len < sizeof(xwm_frame)) return fail(error, "payload shorter than frame header");
    xwm_frame fr;
    memcpy(&fr, payload, sizeof(fr));
    if (fr.width == 0 || fr.height == 0 || fr.width > MAX_DIMENSION || fr.height > MAX_DIMENSION)
        return fail(error, "bad frame dimensions");
    if ((uint64_t)fr.width * fr.height > MAX_PIXELS) return fail(error, "frame too large");
    if (fr.buffer_scale < 1 || fr.buffer_scale > XWM_MAX_BUFFER_SCALE)
        return fail(error, "bad buffer scale");
    if (fr.num_rects > fr.width * (size_t)fr.height) return fail(error, "too many rects");

    const size_t rects_len = (size_t)fr.num_rects * sizeof(xwm_rect);
    if (len - sizeof(fr) < rects_len) return fail(error, "payload shorter than rect list");
    std::vector<xwm_rect> rects(fr.num_rects);
    if (rects_len) memcpy(rects.data(), payload + sizeof(fr), rects_len);
    for (const auto &r : rects) {
        if (r.w == 0 || r.h == 0 || (uint32_t)r.x + r.w > fr.width ||
            (uint32_t)r.y + r.h > fr.height)
            return fail(error, "rect outside surface");
    }

    const bool partial = !rects.empty();
    if (partial &&
        (fb.width != fr.width || fb.height != fr.height || fb.format != fr.format ||
         fb.scale != fr.buffer_scale || fb.pixels.size() != (size_t)fr.width * fr.height * 4))
        return fail(error, "rect update does not match current framebuffer");

    const uint8_t *data     = payload + sizeof(fr) + rects_len;
    const size_t   data_len = len - sizeof(fr) - rects_len;
    const size_t   expected = covered_bytes(fr.width, fr.height, rects);
    if (data_len < fr.pixel_data_bytes) return fail(error, "payload shorter than pixel data");

    std::vector<uint8_t> inflated;
    const uint8_t       *src = data;
    switch (fr.encoding) {
    case XWM_ENC_RAW:
        if (fr.pixel_data_bytes != expected) return fail(error, "raw pixel size mismatch");
        break;
    case XWM_ENC_ZLIB:
    case XWM_ENC_DIRTY: {
        // deflate expands at most ~1032:1; don't allocate for data that can't fill it
        if (expected / 1032 > (size_t)fr.pixel_data_bytes + 64)
            return fail(error, "zlib data too short for the frame");
        inflated.resize(expected);
        uLongf got = (uLongf)expected;
        if (uncompress(inflated.data(), &got, data, fr.pixel_data_bytes) != Z_OK || got != expected)
            return fail(error, "zlib data corrupt or wrong size");
        src = inflated.data();
        break;
    }
    case XWM_ENC_ZSTD: {
        // The frame must say it holds exactly the covered pixels, and can't
        // be shorter than that much data takes (a 128 KiB block is at least
        // 4 bytes): don't allocate for anything else.
        if (ZSTD_getFrameContentSize(data, fr.pixel_data_bytes) != expected ||
            expected / ((size_t)128 * 1024) * 4 > (size_t)fr.pixel_data_bytes + 64)
            return fail(error, "zstd frame missing or of the wrong size");
        inflated.resize(expected);
        size_t got = ZSTD_decompress(inflated.data(), expected, data, fr.pixel_data_bytes);
        if (ZSTD_isError(got) || got != expected)
            return fail(error, "zstd data corrupt or wrong size");
        src = inflated.data();
        break;
    }
    default:
        return fail(error, "unknown encoding");
    }

    // Validated: apply.
    if (!partial) {
        fb.width  = fr.width;
        fb.height = fr.height;
        fb.format = fr.format;
        fb.scale  = fr.buffer_scale;
        if (!inflated.empty())
            fb.pixels = std::move(inflated); // no second full-size copy
        else
            fb.pixels.assign(src, src + expected);
    } else {
        const size_t stride = (size_t)fb.width * 4;
        for (const auto &r : rects) {
            const size_t row = (size_t)r.w * 4;
            for (uint32_t y = 0; y < r.h; ++y) {
                memcpy(fb.pixels.data() + (size_t)(r.y + y) * stride + (size_t)r.x * 4, src, row);
                src += row;
            }
        }
    }
    if (rects_out) *rects_out = std::move(rects);
    return true;
}
