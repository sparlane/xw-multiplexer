#include "shm_buffers.hpp"
#include "display_impl.hpp"
#include "../common/log.hpp"

#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void destroy_buffer(ShmBuffer &b)
{
    if (b.buffer) wl_buffer_destroy(b.buffer);
    if (b.data) munmap(b.data, b.size);
    b.buffer = nullptr;
    b.data   = nullptr;
}

void shm_clear(ShmBufferSet &set)
{
    for (auto &b : set.bufs) destroy_buffer(*b);
    set.bufs.clear();
    set.want_redraw = false;
    set.damage_all  = true;
    set.damage.clear();
}

static void buffer_release(void *data, struct wl_buffer *)
{
    auto *b = (ShmBuffer *)data;
    b->busy = false;
    if (b->owner->want_redraw) display_redraw_surface(b->owner->impl, b->owner->id);
}
static const struct wl_buffer_listener buffer_listener = {buffer_release};

static std::unique_ptr<ShmBuffer> alloc_buffer(ShmBufferSet &set)
{
    if (!set.impl->shm || set.width == 0 || set.height == 0) return nullptr;
    auto b   = std::make_unique<ShmBuffer>();
    b->owner = &set;
    b->size  = (size_t)set.width * set.height * 4;
    int fd   = memfd_create("xwm-viewer-buf", MFD_CLOEXEC);
    if (fd < 0) return nullptr;
    if (ftruncate(fd, (off_t)b->size) < 0) {
        close(fd);
        return nullptr;
    }
    b->data = mmap(nullptr, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (b->data == MAP_FAILED) {
        b->data = nullptr;
        close(fd);
        return nullptr;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(set.impl->shm, fd, (int32_t)b->size);
    b->buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)set.width, (int32_t)set.height,
                                          (int32_t)(set.width * 4), WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!b->buffer) {
        munmap(b->data, b->size);
        return nullptr;
    }
    wl_buffer_add_listener(b->buffer, &buffer_listener, b.get());
    return b;
}

void shm_note_damage(ShmBufferSet &set, uint32_t width, uint32_t height,
                     const std::vector<xwm_rect> &rects)
{
    if (width != set.width || height != set.height) {
        const bool waiting = set.want_redraw;
        shm_clear(set);
        set.width       = width;
        set.height      = height;
        set.want_redraw = waiting;
        return;
    }
    if (rects.empty()) {
        set.damage_all = true;
        set.damage.clear();
    } else if (!set.damage_all) {
        set.damage.insert(set.damage.end(), rects.begin(), rects.end());
        if (set.damage.size() > SHM_MAX_STALE_RECTS) {
            set.damage_all = true;
            set.damage.clear();
        }
    }
    for (auto &b : set.bufs) {
        if (b->stale) continue;
        if (rects.empty() || b->stale_rects.size() + rects.size() > SHM_MAX_STALE_RECTS) {
            b->stale = true;
            b->stale_rects.clear();
        } else {
            b->stale_rects.insert(b->stale_rects.end(), rects.begin(), rects.end());
        }
    }
}

static void copy_rect(ShmBuffer &b, uint32_t width, const uint8_t *pixels, const xwm_rect &r)
{
    const size_t stride = (size_t)width * 4;
    for (uint32_t y = r.y; y < r.y + r.h; ++y) {
        const size_t off = y * stride + (size_t)r.x * 4;
        memcpy((uint8_t *)b.data + off, pixels + off, (size_t)r.w * 4);
    }
}

bool shm_draw(ShmBufferSet &set, struct wl_surface *surf, const uint8_t *pixels)
{
    ShmBuffer *b = nullptr;
    for (auto &c : set.bufs) {
        c->owner = &set; // in case the set was moved
        if (!b && !c->busy) b = c.get();
    }
    if (!b && set.bufs.size() < SHM_MAX_BUFFERS) {
        if (auto nb = alloc_buffer(set)) {
            b = nb.get();
            set.bufs.push_back(std::move(nb));
            XWM_LOG_DEBUG << "xw-view: surface " << set.id << ": buffer " << set.bufs.size() << " ("
                          << set.width << "x" << set.height << ")" << std::endl;
        } else {
            fprintf(stderr, "xw-view: can't allocate a %ux%u buffer\n", set.width, set.height);
        }
    }
    if (!b) {
        if (!set.want_redraw) {
            XWM_LOG_DEBUG << "xw-view: surface " << set.id << ": waiting for a buffer" << std::endl;
        }
        set.want_redraw = true;
        return false;
    }

    if (b->stale)
        memcpy(b->data, pixels, b->size);
    else
        for (const auto &r : b->stale_rects) copy_rect(*b, set.width, pixels, r);
    b->stale = false;
    b->stale_rects.clear();

    wl_surface_attach(surf, b->buffer, 0, 0);
    if (set.damage_all)
        wl_surface_damage_buffer(surf, 0, 0, (int32_t)set.width, (int32_t)set.height);
    else
        for (const auto &r : set.damage) wl_surface_damage_buffer(surf, r.x, r.y, r.w, r.h);
    b->busy         = true;
    set.want_redraw = false;
    set.damage_all  = false;
    set.damage.clear();
    return true;
}
