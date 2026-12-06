// libFuzzer target: FRAME payloads applied to a framebuffer, as the viewer
// does with what the server sends (common/frame_codec.cpp).
//
// The input is two payloads: a 2-byte length, the first payload (usually a
// full frame), then the second (often a rect update applied on top of it).
#include "../common/frame_codec.hpp"
#include <string.h>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2) return 0;
    size_t first = (size_t)data[0] | ((size_t)data[1] << 8);
    data += 2;
    size -= 2;
    if (first > size) first = size;

    xwm_framebuffer       fb;
    std::vector<xwm_rect> rects;
    if (xwm_apply_frame(fb, data, first, &rects)) {
        // A frame that applied leaves a consistent framebuffer.
        if (fb.pixels.size() != (size_t)fb.width * fb.height * 4) __builtin_trap();
    }
    xwm_apply_frame(fb, data + first, size - first, &rects);
    if (fb.pixels.size() != (size_t)fb.width * fb.height * 4) __builtin_trap();
    return 0;
}
