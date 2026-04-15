#include "picker.hpp"
#include "display_impl.hpp"
#include "../xdg-shell-client.h"

#include <wayland-client.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <climits>
#include <algorithm>
#include <vector>
#include <string>

// ---------------------------------------------------------------------------
// 8×8 bitmap font — printable ASCII 0x20–0x7F (96 entries)
// Bit 7 of each byte is the leftmost pixel; row 0 is the top.
// Data adapted from the IBM PC VGA 8×8 ROM font (public domain).
// ---------------------------------------------------------------------------
static const uint8_t font8x8[96][8] = {
    { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 }, // 0x20 ' '
    { 0x18,0x18,0x18,0x18,0x00,0x00,0x18,0x00 }, // 0x21 '!'
    { 0x66,0x66,0x24,0x00,0x00,0x00,0x00,0x00 }, // 0x22 '"'
    { 0x6C,0x6C,0xFE,0x6C,0xFE,0x6C,0x6C,0x00 }, // 0x23 '#'
    { 0x18,0x3E,0x60,0x3C,0x06,0x7C,0x18,0x00 }, // 0x24 '$'
    { 0xC2,0xC6,0x0C,0x18,0x30,0x66,0xC6,0x00 }, // 0x25 '%'
    { 0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00 }, // 0x26 '&'
    { 0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00 }, // 0x27 '\''
    { 0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00 }, // 0x28 '('
    { 0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00 }, // 0x29 ')'
    { 0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00 }, // 0x2A '*'
    { 0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00 }, // 0x2B '+'
    { 0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30 }, // 0x2C ','
    { 0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00 }, // 0x2D '-'
    { 0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00 }, // 0x2E '.'
    { 0x06,0x0C,0x18,0x30,0x60,0xC0,0x00,0x00 }, // 0x2F '/'
    { 0x3C,0x66,0x6E,0x7E,0x76,0x66,0x3C,0x00 }, // 0x30 '0'
    { 0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00 }, // 0x31 '1'
    { 0x3C,0x66,0x06,0x1C,0x30,0x66,0x7E,0x00 }, // 0x32 '2'
    { 0x3C,0x66,0x06,0x1C,0x06,0x66,0x3C,0x00 }, // 0x33 '3'
    { 0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x1E,0x00 }, // 0x34 '4'
    { 0x7E,0x60,0x7C,0x06,0x06,0x66,0x3C,0x00 }, // 0x35 '5'
    { 0x1C,0x30,0x60,0x7C,0x66,0x66,0x3C,0x00 }, // 0x36 '6'
    { 0x7E,0x66,0x0C,0x18,0x30,0x30,0x30,0x00 }, // 0x37 '7'
    { 0x3C,0x66,0x66,0x3C,0x66,0x66,0x3C,0x00 }, // 0x38 '8'
    { 0x3C,0x66,0x66,0x3E,0x06,0x0C,0x38,0x00 }, // 0x39 '9'
    { 0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00 }, // 0x3A ':'
    { 0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x30 }, // 0x3B ';'
    { 0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00 }, // 0x3C '<'
    { 0x00,0x00,0x7E,0x00,0x7E,0x00,0x00,0x00 }, // 0x3D '='
    { 0x60,0x30,0x18,0x0C,0x18,0x30,0x60,0x00 }, // 0x3E '>'
    { 0x3C,0x66,0x06,0x0C,0x18,0x00,0x18,0x00 }, // 0x3F '?'
    { 0x3C,0x66,0xDE,0xDE,0xDC,0xC0,0x3E,0x00 }, // 0x40 '@'
    { 0x18,0x3C,0x66,0x7E,0x66,0x66,0x66,0x00 }, // 0x41 'A'
    { 0x7C,0x66,0x66,0x7C,0x66,0x66,0x7C,0x00 }, // 0x42 'B'
    { 0x3C,0x66,0xC0,0xC0,0xC0,0x66,0x3C,0x00 }, // 0x43 'C'
    { 0x78,0x6C,0x66,0x66,0x66,0x6C,0x78,0x00 }, // 0x44 'D'
    { 0x7E,0x60,0x60,0x78,0x60,0x60,0x7E,0x00 }, // 0x45 'E'
    { 0x7E,0x60,0x60,0x78,0x60,0x60,0x60,0x00 }, // 0x46 'F'
    { 0x3C,0x66,0xC0,0xCE,0xC6,0x66,0x3E,0x00 }, // 0x47 'G'
    { 0x66,0x66,0x66,0x7E,0x66,0x66,0x66,0x00 }, // 0x48 'H'
    { 0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00 }, // 0x49 'I'
    { 0x1E,0x0C,0x0C,0x0C,0xCC,0xCC,0x78,0x00 }, // 0x4A 'J'
    { 0x66,0x6C,0x78,0x70,0x78,0x6C,0x66,0x00 }, // 0x4B 'K'
    { 0x60,0x60,0x60,0x60,0x60,0x60,0x7E,0x00 }, // 0x4C 'L'
    { 0xC6,0xEE,0xFE,0xD6,0xC6,0xC6,0xC6,0x00 }, // 0x4D 'M'
    { 0xC6,0xE6,0xF6,0xDE,0xCE,0xC6,0xC6,0x00 }, // 0x4E 'N'
    { 0x3C,0x66,0x66,0x66,0x66,0x66,0x3C,0x00 }, // 0x4F 'O'
    { 0x7C,0x66,0x66,0x7C,0x60,0x60,0x60,0x00 }, // 0x50 'P'
    { 0x3C,0x66,0x66,0x66,0x76,0x3C,0x0E,0x00 }, // 0x51 'Q'
    { 0x7C,0x66,0x66,0x7C,0x6C,0x66,0x66,0x00 }, // 0x52 'R'
    { 0x3C,0x66,0x60,0x3C,0x06,0x66,0x3C,0x00 }, // 0x53 'S'
    { 0x7E,0x18,0x18,0x18,0x18,0x18,0x18,0x00 }, // 0x54 'T'
    { 0x66,0x66,0x66,0x66,0x66,0x66,0x3C,0x00 }, // 0x55 'U'
    { 0x66,0x66,0x66,0x66,0x66,0x3C,0x18,0x00 }, // 0x56 'V'
    { 0xC6,0xC6,0xC6,0xD6,0xFE,0xEE,0xC6,0x00 }, // 0x57 'W'
    { 0xC6,0x6C,0x38,0x38,0x6C,0xC6,0xC6,0x00 }, // 0x58 'X'
    { 0x66,0x66,0x66,0x3C,0x18,0x18,0x18,0x00 }, // 0x59 'Y'
    { 0x7E,0x06,0x0C,0x18,0x30,0x60,0x7E,0x00 }, // 0x5A 'Z'
    { 0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00 }, // 0x5B '['
    { 0xC0,0x60,0x30,0x18,0x0C,0x06,0x00,0x00 }, // 0x5C '\'
    { 0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00 }, // 0x5D ']'
    { 0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00 }, // 0x5E '^'
    { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF }, // 0x5F '_'
    { 0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00 }, // 0x60 '`'
    { 0x00,0x00,0x3C,0x06,0x3E,0x66,0x3E,0x00 }, // 0x61 'a'
    { 0x60,0x60,0x7C,0x66,0x66,0x66,0x7C,0x00 }, // 0x62 'b'
    { 0x00,0x00,0x3C,0x60,0x60,0x60,0x3C,0x00 }, // 0x63 'c'
    { 0x06,0x06,0x3E,0x66,0x66,0x66,0x3E,0x00 }, // 0x64 'd'
    { 0x00,0x00,0x3C,0x66,0x7E,0x60,0x3C,0x00 }, // 0x65 'e'
    { 0x1C,0x30,0x7C,0x30,0x30,0x30,0x30,0x00 }, // 0x66 'f'
    { 0x00,0x00,0x3E,0x66,0x66,0x3E,0x06,0x3C }, // 0x67 'g'
    { 0x60,0x60,0x7C,0x66,0x66,0x66,0x66,0x00 }, // 0x68 'h'
    { 0x18,0x00,0x18,0x18,0x18,0x18,0x18,0x00 }, // 0x69 'i'
    { 0x0C,0x00,0x0C,0x0C,0x0C,0x0C,0x6C,0x38 }, // 0x6A 'j'
    { 0x60,0x60,0x66,0x6C,0x78,0x6C,0x66,0x00 }, // 0x6B 'k'
    { 0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00 }, // 0x6C 'l'
    { 0x00,0x00,0xCC,0xFE,0xD6,0xC6,0xC6,0x00 }, // 0x6D 'm'
    { 0x00,0x00,0x7C,0x66,0x66,0x66,0x66,0x00 }, // 0x6E 'n'
    { 0x00,0x00,0x3C,0x66,0x66,0x66,0x3C,0x00 }, // 0x6F 'o'
    { 0x00,0x00,0x7C,0x66,0x66,0x7C,0x60,0x60 }, // 0x70 'p'
    { 0x00,0x00,0x3E,0x66,0x66,0x3E,0x06,0x06 }, // 0x71 'q'
    { 0x00,0x00,0x6C,0x76,0x60,0x60,0x60,0x00 }, // 0x72 'r'
    { 0x00,0x00,0x3E,0x60,0x3C,0x06,0x7C,0x00 }, // 0x73 's'
    { 0x30,0x30,0x7C,0x30,0x30,0x30,0x1C,0x00 }, // 0x74 't'
    { 0x00,0x00,0x66,0x66,0x66,0x66,0x3E,0x00 }, // 0x75 'u'
    { 0x00,0x00,0x66,0x66,0x66,0x3C,0x18,0x00 }, // 0x76 'v'
    { 0x00,0x00,0xC6,0xD6,0xFE,0x6C,0x6C,0x00 }, // 0x77 'w'
    { 0x00,0x00,0xC6,0x6C,0x38,0x6C,0xC6,0x00 }, // 0x78 'x'
    { 0x00,0x00,0x66,0x66,0x3E,0x06,0x3C,0x00 }, // 0x79 'y'
    { 0x00,0x00,0x7E,0x0C,0x18,0x30,0x7E,0x00 }, // 0x7A 'z'
    { 0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00 }, // 0x7B '{'
    { 0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00 }, // 0x7C '|'
    { 0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00 }, // 0x7D '}'
    { 0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00 }, // 0x7E '~'
    { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 }, // 0x7F (unused)
};

// ---------------------------------------------------------------------------
// Layout constants
// ---------------------------------------------------------------------------
static const int PW        = 300;  // picker window width (px)
static const int HDR_H     = 30;   // header row height
static const int ROW_H     = 26;   // per-surface row height
static const int PAD       =  8;   // horizontal padding
static const int DOT       = 10;   // visibility indicator size
static const int FW        =  8;   // font glyph width
static const int FH        =  8;   // font glyph height
static const int KERN      =  1;   // inter-glyph spacing

// ARGB8888 colours
static const uint32_t C_HDR    = 0xFF1A1A2E;
static const uint32_t C_EVEN   = 0xFF22222E;
static const uint32_t C_ODD    = 0xFF1E1E2A;
static const uint32_t C_VIS    = 0xFF4CAF50; // green  → visible
static const uint32_t C_HID    = 0xFF616161; // grey   → hidden
static const uint32_t C_PEND   = 0xFFFFB300; // amber  → pending filter
static const uint32_t C_TEXT   = 0xFFE8E8F0;
static const uint32_t C_DIM    = 0xFF888899;

// ---------------------------------------------------------------------------
// Picker struct
// ---------------------------------------------------------------------------
struct Picker {
    ViewerDisplayImpl   *impl;

    struct wl_surface   *wl_surf   = nullptr;
    struct xdg_surface  *xdg_surf  = nullptr;
    struct xdg_toplevel *toplevel  = nullptr;
    struct wl_shm_pool  *shm_pool  = nullptr;
    struct wl_buffer    *buffer    = nullptr;
    void                *shm_data  = nullptr;
    size_t               shm_size  = 0;
    int                  shm_fd    = -1;

    int  cur_h     = HDR_H; // current rendered height
    bool configured = false;
};

// ---------------------------------------------------------------------------
// Low-level drawing helpers
// ---------------------------------------------------------------------------
static void fill_rect(uint32_t *px, int W, int H,
                      int x, int y, int w, int h, uint32_t c)
{
    int x2 = std::min(x + w, W);
    int y2 = std::min(y + h, H);
    for (int r = std::max(y, 0); r < y2; ++r)
        for (int col = std::max(x, 0); col < x2; ++col)
            px[r * W + col] = c;
}

static void draw_glyph(uint32_t *px, int W, int H,
                       int x, int y, uint8_t ch, uint32_t color)
{
    if (ch < 0x20 || ch > 0x7F) ch = '?';
    const uint8_t *g = font8x8[ch - 0x20];
    for (int row = 0; row < FH; ++row) {
        if (y + row >= H) break;
        uint8_t bits = g[row];
        for (int col = 0; col < FW; ++col) {
            if (x + col >= W) break;
            if (x + col >= 0 && y + row >= 0 && (bits & (0x80u >> col)))
                px[(y + row) * W + (x + col)] = color;
        }
    }
}

// Draw text, stopping before pixel x = max_x.
static void draw_text(uint32_t *px, int W, int H,
                      int x, int y, const char *s, uint32_t color, int max_x = INT_MAX)
{
    for (; *s; ++s, x += FW + KERN) {
        if (x + FW > max_x) break;
        draw_glyph(px, W, H, x, y, (uint8_t)*s, color);
    }
}

// ---------------------------------------------------------------------------
// SHM management
// ---------------------------------------------------------------------------
static bool picker_ensure_shm(Picker *p, int w, int h)
{
    size_t need = (size_t)w * (size_t)h * 4;
    bool dims_changed = (w != PW || h != p->cur_h);

    if (need > p->shm_size) {
        if (p->buffer)   { wl_buffer_destroy(p->buffer);           p->buffer   = nullptr; }
        if (p->shm_pool) { wl_shm_pool_destroy(p->shm_pool);       p->shm_pool = nullptr; }
        if (p->shm_data) { munmap(p->shm_data, p->shm_size);       p->shm_data = nullptr; }
        if (p->shm_fd >= 0) { close(p->shm_fd);                    p->shm_fd   = -1; }

        p->shm_fd = memfd_create("xwm-picker", MFD_CLOEXEC);
        if (p->shm_fd < 0) return false;
        if (ftruncate(p->shm_fd, (off_t)need) < 0) return false;
        p->shm_data = mmap(nullptr, need, PROT_READ | PROT_WRITE,
                           MAP_SHARED, p->shm_fd, 0);
        if (p->shm_data == MAP_FAILED) { p->shm_data = nullptr; return false; }
        p->shm_size = need;
        p->shm_pool = wl_shm_create_pool(p->impl->shm, p->shm_fd, (int32_t)need);
        p->buffer   = wl_shm_pool_create_buffer(p->shm_pool, 0,
                          w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    } else if (dims_changed) {
        if (p->buffer) { wl_buffer_destroy(p->buffer); p->buffer = nullptr; }
        p->buffer = wl_shm_pool_create_buffer(p->shm_pool, 0,
                        w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    }
    p->cur_h = h;
    return true;
}

// ---------------------------------------------------------------------------
// Redraw
// ---------------------------------------------------------------------------
void picker_refresh(Picker *p)
{
    if (!p || !p->configured || !p->wl_surf) return;

    // Collect toplevel surfaces sorted by id
    std::vector<std::pair<uint32_t, ViewerSurface *>> surfs(
        p->impl->surfaces.begin(), p->impl->surfaces.end());
    std::sort(surfs.begin(), surfs.end());

    // Collect pending surfaces sorted by id
    std::vector<std::pair<uint32_t, const PendingSurface *>> pends;
    for (auto &[id, ps] : p->impl->pending_surfaces)
        pends.push_back({id, &ps});
    std::sort(pends.begin(), pends.end());

    int n   = (int)surfs.size() + (int)pends.size();
    int h   = HDR_H + std::max(1, n) * ROW_H;
    if (!picker_ensure_shm(p, PW, h)) return;

    auto *px = (uint32_t *)p->shm_data;

    // Header
    fill_rect(px, PW, h, 0, 0, PW, HDR_H, C_HDR);
    draw_text(px, PW, h, PAD, (HDR_H - FH) / 2, "Windows", C_TEXT);

    int row = 0;

    // Toplevel surfaces
    for (auto &[id, vs] : surfs) {
        int ry = HDR_H + row * ROW_H;
        fill_rect(px, PW, h, 0, ry, PW, ROW_H, (row & 1) ? C_ODD : C_EVEN);

        bool vis = !vs->hidden;
        fill_rect(px, PW, h, PAD, ry + (ROW_H - DOT) / 2, DOT, DOT,
                  vis ? C_VIS : C_HID);

        const char *label = vs->title.empty()
            ? vs->app_id.c_str() : vs->title.c_str();
        char fallback[32];
        if (!*label) { snprintf(fallback, sizeof(fallback), "surface %u", id); label = fallback; }

        draw_text(px, PW, h, PAD + DOT + PAD, ry + (ROW_H - FH) / 2,
                  label, vis ? C_TEXT : C_DIM, PW - PAD);
        ++row;
    }

    // Pending surfaces (filter waiting)
    for (auto &[id, ps] : pends) {
        int ry = HDR_H + row * ROW_H;
        fill_rect(px, PW, h, 0, ry, PW, ROW_H, (row & 1) ? C_ODD : C_EVEN);

        fill_rect(px, PW, h, PAD, ry + (ROW_H - DOT) / 2, DOT, DOT, C_PEND);

        const char *label = ps->title.empty()
            ? ps->app_id.c_str() : ps->title.c_str();
        char fallback[32];
        if (!*label) { snprintf(fallback, sizeof(fallback), "surface %u", id); label = fallback; }

        draw_text(px, PW, h, PAD + DOT + PAD, ry + (ROW_H - FH) / 2,
                  label, C_DIM, PW - PAD);
        ++row;
    }

    // Empty placeholder
    if (n == 0) {
        fill_rect(px, PW, h, 0, HDR_H, PW, ROW_H, C_EVEN);
        draw_text(px, PW, h, PAD * 2, HDR_H + (ROW_H - FH) / 2,
                  "No windows", C_DIM);
    }

    wl_surface_attach(p->wl_surf, p->buffer, 0, 0);
    wl_surface_damage_buffer(p->wl_surf, 0, 0, PW, h);
    wl_surface_commit(p->wl_surf);
    wl_display_flush(p->impl->display);
}

// ---------------------------------------------------------------------------
// Click handling — toggle visibility of the clicked row
// ---------------------------------------------------------------------------
void picker_handle_click(Picker *p, int32_t x, int32_t y)
{
    (void)x;
    if (y < HDR_H) return;

    std::vector<std::pair<uint32_t, ViewerSurface *>> surfs(
        p->impl->surfaces.begin(), p->impl->surfaces.end());
    std::sort(surfs.begin(), surfs.end());

    std::vector<std::pair<uint32_t, PendingSurface *>> pends;
    for (auto &[id, ps] : p->impl->pending_surfaces)
        pends.push_back({id, &ps});
    std::sort(pends.begin(), pends.end());

    int row = (y - HDR_H) / ROW_H;
    int ns  = (int)surfs.size();
    int np  = (int)pends.size();

    if (row < ns) {
        // Toggle show/hide
        auto [id, vs] = surfs[row];
        if (vs->hidden) vs_show(p->impl, vs);
        else            vs_hide(p->impl, vs);
        picker_refresh(p);
    } else if (row < ns + np) {
        // Promote a pending surface regardless of the filter
        auto [id, ps] = pends[row - ns];
        vs_promote_pending(p->impl, *ps);
        p->impl->pending_surfaces.erase(id);
        picker_refresh(p);
    }
}

// ---------------------------------------------------------------------------
// xdg_surface / xdg_toplevel listeners for the picker window
// ---------------------------------------------------------------------------
static void picker_xdg_configure(void *data, struct xdg_surface *surf, uint32_t serial)
{
    auto *p = (Picker *)data;
    p->configured = true;
    xdg_surface_ack_configure(surf, serial);
    picker_refresh(p);
}
static const struct xdg_surface_listener picker_xdg_listener = {
    .configure = picker_xdg_configure,
};

static void picker_tl_configure(void *, struct xdg_toplevel *,
                                  int32_t, int32_t, struct wl_array *) {}
static void picker_tl_close(void *, struct xdg_toplevel *) {}  // keep open
static void picker_tl_configure_bounds(void *, struct xdg_toplevel *, int32_t, int32_t) {}
static void picker_tl_wm_capabilities(void *, struct xdg_toplevel *, struct wl_array *) {}
static const struct xdg_toplevel_listener picker_tl_listener = {
    .configure        = picker_tl_configure,
    .close            = picker_tl_close,
    .configure_bounds = picker_tl_configure_bounds,
    .wm_capabilities  = picker_tl_wm_capabilities,
};

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
Picker *picker_create(ViewerDisplayImpl *impl)
{
    auto *p   = new Picker{};
    p->impl   = impl;

    p->wl_surf  = wl_compositor_create_surface(impl->compositor);
    p->xdg_surf = xdg_wm_base_get_xdg_surface(impl->wm_base, p->wl_surf);
    xdg_surface_add_listener(p->xdg_surf, &picker_xdg_listener, p);
    p->toplevel = xdg_surface_get_toplevel(p->xdg_surf);
    xdg_toplevel_add_listener(p->toplevel, &picker_tl_listener, p);
    xdg_toplevel_set_title(p->toplevel, "xw-view — Windows");

    wl_surface_commit(p->wl_surf);
    wl_display_roundtrip(impl->display); // wait for initial configure

    impl->picker_wl_surf = p->wl_surf;
    return p;
}

void picker_destroy(Picker *p)
{
    if (!p) return;
    if (p->impl) p->impl->picker_wl_surf = nullptr;
    if (p->buffer)   wl_buffer_destroy(p->buffer);
    if (p->shm_pool) wl_shm_pool_destroy(p->shm_pool);
    if (p->shm_data) munmap(p->shm_data, p->shm_size);
    if (p->shm_fd >= 0) close(p->shm_fd);
    if (p->toplevel) xdg_toplevel_destroy(p->toplevel);
    if (p->xdg_surf) xdg_surface_destroy(p->xdg_surf);
    if (p->wl_surf)  wl_surface_destroy(p->wl_surf);
    delete p;
}
