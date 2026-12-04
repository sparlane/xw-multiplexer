#include <iostream>
#include <wayland-server.h>
#include "xdg-shell-server.h"

struct xwm_state {
};

struct xwm_surface_data {
};

void xwm_surface_data_destroy(wl_resource *res)
{
    struct xwm_surface_data *client_data =
        (struct xwm_surface_data *)wl_resource_get_user_data(res);

    free(client_data);
}

static void wl_surface_destroy(struct wl_client *client, struct wl_resource *res)
{
    std::cout << "wl_surface.destroy" << std::endl;
}

static void wl_surface_attach(struct wl_client *client, struct wl_resource *res,
                              struct wl_resource *buffer, int32_t x, int32_t y)
{
    std::cout << "wl_surface.attach buffer=" << buffer << " x=" << x << " y=" << y << std::endl;
}

static void wl_surface_damage(struct wl_client *client, struct wl_resource *res, int32_t x,
                              int32_t y, int32_t width, int32_t height)
{
    std::cout << "wl_surface.damage x=" << x << " y=" << y << " w=" << width << " h=" << height
              << std::endl;
}

static void wl_surface_frame(struct wl_client *client, struct wl_resource *res, uint32_t callback)
{
    std::cout << "wl_surface.frame callback=" << callback << std::endl;
}

static void wl_surface_set_opaque_region(struct wl_client *client, struct wl_resource *res,
                                         struct wl_resource *region)
{
    std::cout << "wl_surface.set_opaque_region region=" << region << std::endl;
}

static void wl_surface_set_input_region(struct wl_client *client, struct wl_resource *res,
                                        struct wl_resource *region)
{
    std::cout << "wl_surface.set_input_region region=" << region << std::endl;
}

static void wl_surface_commit(struct wl_client *client, struct wl_resource *res)
{
    std::cout << "wl_surface.commit" << std::endl;
}

static void wl_surface_set_buffer_transform(struct wl_client *client, struct wl_resource *res,
                                            int32_t transform)
{
    std::cout << "wl_surface.set_buffer_transform transform=" << transform << std::endl;
}

static void wl_surface_set_buffer_scale(struct wl_client *client, struct wl_resource *res,
                                        int32_t scale)
{
    std::cout << "wl_surface.set_buffer_scale scale=" << scale << std::endl;
}

static const struct wl_surface_interface wl_surface_implementation = {
    .destroy              = wl_surface_destroy,
    .attach               = wl_surface_attach,
    .damage               = wl_surface_damage,
    .frame                = wl_surface_frame,
    .set_opaque_region    = wl_surface_set_opaque_region,
    .set_input_region     = wl_surface_set_input_region,
    .commit               = wl_surface_commit,
    .set_buffer_transform = wl_surface_set_buffer_transform,
    .set_buffer_scale     = wl_surface_set_buffer_scale,
};

struct xwm_compositor_data {
};

void xwm_compositor_data_destroy(wl_resource *res)
{
    struct xwm_compositor_data *client_data =
        (struct xwm_compositor_data *)wl_resource_get_user_data(res);

    free(client_data);
}

void xwm_compositor_create_surface(wl_client *client, wl_resource *res, uint32_t id)
{
    std::cout << "Create surface" << std::endl;

    struct xwm_surface_data *client_data =
        (struct xwm_surface_data *)calloc(1, sizeof(*client_data));

    auto resource =
        wl_resource_create(client, &wl_surface_interface, wl_surface_interface.version, id);

    wl_resource_set_implementation(resource, &wl_surface_implementation, client_data,
                                   xwm_surface_data_destroy);
}

void xwm_compositor_create_region(wl_client *client, wl_resource *res, uint32_t id)
{
    std::cout << "Create region" << std::endl;
}

static const struct wl_compositor_interface wl_compositor_implementation = {
    .create_surface = xwm_compositor_create_surface,
    .create_region  = xwm_compositor_create_region,
};

void compositor_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    std::cout << "Compositor Bind" << std::endl;
    // struct xwm_state *state = (struct xwm_state *)data;

    struct xwm_compositor_data *client_data =
        (struct xwm_compositor_data *)calloc(1, sizeof(*client_data));

    auto resource =
        wl_resource_create(client, &wl_compositor_interface, wl_compositor_interface.version, id);

    wl_resource_set_implementation(resource, &wl_compositor_implementation, client_data,
                                   xwm_compositor_data_destroy);
}

void ddm_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    std::cout << "DDM Bind" << std::endl;
}

struct xdg_surface_data {
    wl_resource *surface;
};

void xdg_surface_data_destroy(wl_resource *res)
{
    xdg_surface_data *d = (xdg_surface_data *)wl_resource_get_user_data(res);
    if (!d) return;
    if (d->surface) wl_resource_destroy(d->surface);
    free(d);
}

static void xdg_surface_destroy(wl_client *client, wl_resource *res)
{
    std::cout << "xdg_surface.destroy" << std::endl;
}

static void xdg_surface_get_toplevel(wl_client *client, wl_resource *res, uint32_t id)
{
    std::cout << "xdg_surface.get_toplevel id=" << id << std::endl;
}

static void xdg_surface_get_popup(wl_client *client, wl_resource *res, uint32_t id,
                                  wl_resource *parent, wl_resource *positioner)
{
    std::cout << "xdg_surface.get_popup id=" << id << " parent=" << parent
              << " positioner=" << positioner << std::endl;
}

static void xdg_surface_set_window_geometry(wl_client *client, wl_resource *res, int32_t x,
                                            int32_t y, int32_t width, int32_t height)
{
    std::cout << "xdg_surface.set_window_geometry x=" << x << " y=" << y << " w=" << width
              << " h=" << height << std::endl;
}

static void xdg_surface_ack_configure(wl_client *client, wl_resource *res, uint32_t serial)
{
    std::cout << "xdg_surface.ack_configure serial=" << serial << std::endl;
}

static const struct xdg_surface_interface xdg_surface_implementation = {
    .destroy             = xdg_surface_destroy,
    .get_toplevel        = xdg_surface_get_toplevel,
    .get_popup           = xdg_surface_get_popup,
    .set_window_geometry = xdg_surface_set_window_geometry,
    .ack_configure       = xdg_surface_ack_configure,
};

struct xwm_xdg_wm_base_data {
};

void xwm_xdg_wm_base_data_destroy(wl_resource *res)
{
    struct xwm_xdg_wm_base_data *client_data =
        (struct xwm_xdg_wm_base_data *)wl_resource_get_user_data(res);

    free(client_data);
}

void xdg_wm_create_positioner(wl_client *client, wl_resource *res, uint32_t id)
{
    std::cout << "XDG WM Create Positioner" << std::endl;
}

void xdg_wm_get_surface(wl_client *client, wl_resource *res, uint32_t id, wl_resource *surface)
{
    std::cout << "XDG WM Get Surface" << std::endl;

    if (wl_resource_get_client(surface) != client) {
        wl_resource_post_error(res, 1, "surface belongs to another client");
    }

    xdg_surface_data *client_data = (xdg_surface_data *)calloc(1, sizeof(*client_data));

    auto resource =
        wl_resource_create(client, &xdg_surface_interface, xdg_surface_interface.version, id);

    wl_resource_set_implementation(resource, &xdg_surface_implementation, client_data,
                                   xdg_surface_data_destroy);
}

void xdg_wm_pong(wl_client *client, wl_resource *res, uint32_t id)
{
    std::cout << "XDG WM Pong" << std::endl;
}

static const struct xdg_wm_base_interface xdg_wm_base_implementation = {
    .create_positioner = xdg_wm_create_positioner,
    .get_xdg_surface   = xdg_wm_get_surface,
    .pong              = xdg_wm_pong,
};

void xdg_wm_base_bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    std::cout << "XDM WM Base Bind" << std::endl;

    struct xwm_xdg_wm_base_data *client_data =
        (struct xwm_xdg_wm_base_data *)calloc(1, sizeof(*client_data));

    auto resource =
        wl_resource_create(client, &xdg_wm_base_interface, xdg_wm_base_interface.version, id);

    wl_resource_set_implementation(resource, &xdg_wm_base_implementation, client_data,
                                   xwm_xdg_wm_base_data_destroy);
}

int main()
{
    auto              display = wl_display_create();
    struct xwm_state *state   = (struct xwm_state *)calloc(1, sizeof(struct xwm_state));

    auto socket = wl_display_add_socket_auto(display);
    if (!socket) {
        std::cerr << "Failed to create socket" << std::endl;
        wl_display_destroy(display);
        return -1;
    }
    std::cout << "Socket: " << socket << std::endl;

    wl_global_create(display, &wl_compositor_interface, 4, state, compositor_bind);
    wl_display_init_shm(display);
    wl_display_add_shm_format(display, WL_SHM_FORMAT_ARGB8888);
    wl_display_add_shm_format(display, WL_SHM_FORMAT_XRGB8888);
    wl_global_create(display, &wl_data_device_manager_interface, 3, state, ddm_bind);
    wl_global_create(display, &xdg_wm_base_interface, 4, state, xdg_wm_base_bind);

    wl_display_run(display);

    wl_display_destroy(display);
}