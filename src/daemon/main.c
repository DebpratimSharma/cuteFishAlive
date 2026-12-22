#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <wayland-client.h>

#include "config.h"
#include "squircle.h"

#include "cutefish-window-hints-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

/*
 * Fixed logical corner surface size.
 * With Cutefish continuous corners, extent = radius * 1.5.
 * 64 logical px accommodates up to radius = 42.0 (slider range: 0..40)
 * without ever remapping surfaces during live slider drags.
 */
#define CORNER_LOGICAL_SIZE 64
#define MAX_OUTPUTS         16
#define MAX_CLIENTS         8
#define NUM_CORNERS         4
#define NUM_BUFFERS         2

/* Matches cutefish_surface_blur_v1.path_command */
enum {
    PATH_CMD_MOVE_TO = 0,
    PATH_CMD_LINE_TO = 1,
    PATH_CMD_CUBIC_TO = 2,
    PATH_CMD_CLOSE = 3,
};

typedef struct ShmBuf {
    struct wl_buffer *wl_buf;
    void *data;
    size_t size;
    int px_size;
    bool busy;
} ShmBuf;

struct Output;

typedef struct CornerWin {
    struct Output *output;
    CfCornerPos pos;
    /* 1x1 logical pixel parent surface so compositor frameAt() never overlaps
     * maximized windows' title bars or close/minimize/maximize buttons. */
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct zxdg_toplevel_decoration_v1 *decoration;
    ShmBuf parent_buf;
    /* Child subsurface holding the actual 64x64 squircle corner mask. */
    struct wl_surface *mask_surface;
    struct wl_subsurface *subsurface;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *frac_scale;
    uint32_t scale120;
    bool configured;
    bool needs_render;
    ShmBuf bufs[NUM_BUFFERS];
} CornerWin;

typedef struct Output {
    bool active;
    struct App *app;
    uint32_t registry_name;
    struct wl_output *wl_output;
    struct zxdg_output_v1 *xdg_output;
    int32_t wl_scale;
    int32_t x, y;
    int32_t width, height;
    bool has_logical_pos;
    bool has_logical_size;
    int32_t placed_x, placed_y, placed_w, placed_h;
    bool corners_mapped;
    CornerWin corners[NUM_CORNERS];
} Output;

typedef struct ClientConn {
    int fd;
    char buf[512];
    size_t len;
} ClientConn;

typedef struct App {
    CfCornersConfig cfg;

    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct zxdg_decoration_manager_v1 *decoration_mgr;
    struct zxdg_output_manager_v1 *xdg_output_mgr;
    struct wp_viewporter *viewporter;
    struct wp_fractional_scale_manager_v1 *frac_scale_mgr;
    struct cutefish_window_hints_v1 *window_hints;

    Output outputs[MAX_OUTPUTS];

    int listen_fd;
    char sock_path[256];
    ClientConn clients[MAX_CLIENTS];

    bool running;
} App;

static volatile sig_atomic_t g_quit_flag = 0;
static volatile sig_atomic_t g_reload_flag = 0;

static void handle_signal(int sig)
{
    if (sig == SIGINT || sig == SIGTERM)
        g_quit_flag = 1;
    else if (sig == SIGHUP || sig == SIGUSR1)
        g_reload_flag = 1;
}

static int create_shm_fd(size_t size)
{
    int fd = memfd_create("cutefish-corners", MFD_CLOEXEC);
    if (fd < 0) {
        const char *runtime = getenv("XDG_RUNTIME_DIR");
        char path[256];
        snprintf(path, sizeof(path), "%s/cf-corners-XXXXXX", runtime && runtime[0] == '/' ? runtime : "/tmp");
        fd = mkstemp(path);
        if (fd < 0)
            return -1;
        unlink(path);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void shm_buf_destroy(ShmBuf *b)
{
    if (b->wl_buf) {
        wl_buffer_destroy(b->wl_buf);
        b->wl_buf = NULL;
    }
    if (b->data && b->data != MAP_FAILED) {
        munmap(b->data, b->size);
        b->data = NULL;
    }
    b->size = 0;
    b->px_size = 0;
    b->busy = false;
}

static void buffer_release(void *data, struct wl_buffer *wl_buf)
{
    (void)wl_buf;
    ShmBuf *b = (ShmBuf *)data;
    b->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static bool shm_buf_ensure(struct wl_shm *shm, ShmBuf *b, int px_size)
{
    if (b->wl_buf && b->px_size == px_size)
        return true;

    shm_buf_destroy(b);

    const int stride = px_size * 4;
    const size_t size = (size_t)stride * (size_t)px_size;
    int fd = create_shm_fd(size);
    if (fd < 0)
        return false;

    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return false;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    close(fd);
    if (!pool) {
        munmap(data, size);
        return false;
    }

    struct wl_buffer *wl_buf = wl_shm_pool_create_buffer(
        pool, 0, px_size, px_size, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!wl_buf) {
        munmap(data, size);
        return false;
    }

    wl_buffer_add_listener(wl_buf, &buffer_listener, b);
    b->wl_buf = wl_buf;
    b->data = data;
    b->size = size;
    b->px_size = px_size;
    b->busy = false;
    return true;
}

static uint32_t corner_effective_scale120(const CornerWin *cw)
{
    if (cw->scale120 >= 60 && cw->scale120 <= 600)
        return cw->scale120;
    int32_t s = cw->output->wl_scale;
    if (s < 1)
        s = 1;
    if (s > 5)
        s = 5;
    return (uint32_t)s * 120u;
}

static void corner_render(CornerWin *cw)
{
    if (!cw->configured || !cw->surface || !cw->mask_surface || !cw->output->app->shm)
        return;

    App *app = cw->output->app;

    /* Ensure the 1x1 transparent parent buffer is attached so the toplevel stays mapped */
    if (!cw->parent_buf.wl_buf) {
        if (!shm_buf_ensure(app->shm, &cw->parent_buf, 1))
            return;
        *(uint32_t *)cw->parent_buf.data = 0u;
        wl_surface_attach(cw->surface, cw->parent_buf.wl_buf, 0, 0);
        wl_surface_damage_buffer(cw->surface, 0, 0, 1, 1);
    }

    const uint32_t scale120 = corner_effective_scale120(cw);
    const double scale = (double)scale120 / 120.0;
    int px_size = (int)llround((double)CORNER_LOGICAL_SIZE * scale);
    if (px_size < CORNER_LOGICAL_SIZE)
        px_size = CORNER_LOGICAL_SIZE;

    ShmBuf *b = NULL;
    for (int i = 0; i < NUM_BUFFERS; ++i) {
        if (!cw->bufs[i].busy) {
            b = &cw->bufs[i];
            break;
        }
    }
    if (!b) {
        /* Both buffers in flight; retry on next pass */
        cw->needs_render = true;
        return;
    }

    if (!shm_buf_ensure(app->shm, b, px_size))
        return;

    if (app->cfg.enabled && app->cfg.radius > 0.0) {
        cf_render_corner_mask((uint32_t *)b->data,
                              px_size,
                              px_size,
                              (double)CORNER_LOGICAL_SIZE,
                              app->cfg.radius,
                              app->cfg.continuous,
                              cw->pos);
    } else {
        memset(b->data, 0, b->size);
    }

    if (cw->viewport) {
        wp_viewport_set_destination(cw->viewport, CORNER_LOGICAL_SIZE, CORNER_LOGICAL_SIZE);
        wl_surface_set_buffer_scale(cw->mask_surface, 1);
    } else {
        int32_t int_scale = cw->output->wl_scale > 0 ? cw->output->wl_scale : 1;
        if (px_size != CORNER_LOGICAL_SIZE * int_scale)
            shm_buf_ensure(app->shm, b, CORNER_LOGICAL_SIZE * int_scale);
        wl_surface_set_buffer_scale(cw->mask_surface, int_scale);
    }

    b->busy = true;
    cw->needs_render = false;

    wl_surface_attach(cw->mask_surface, b->wl_buf, 0, 0);
    wl_surface_damage_buffer(cw->mask_surface, 0, 0, b->px_size, b->px_size);
    wl_surface_commit(cw->mask_surface);
    wl_surface_commit(cw->surface);
}

static void corner_destroy(CornerWin *cw)
{
    for (int i = 0; i < NUM_BUFFERS; ++i)
        shm_buf_destroy(&cw->bufs[i]);
    shm_buf_destroy(&cw->parent_buf);

    if (cw->frac_scale) {
        wp_fractional_scale_v1_destroy(cw->frac_scale);
        cw->frac_scale = NULL;
    }
    if (cw->viewport) {
        wp_viewport_destroy(cw->viewport);
        cw->viewport = NULL;
    }
    if (cw->subsurface) {
        wl_subsurface_destroy(cw->subsurface);
        cw->subsurface = NULL;
    }
    if (cw->mask_surface) {
        wl_surface_destroy(cw->mask_surface);
        cw->mask_surface = NULL;
    }
    if (cw->decoration) {
        zxdg_toplevel_decoration_v1_destroy(cw->decoration);
        cw->decoration = NULL;
    }
    if (cw->toplevel) {
        xdg_toplevel_destroy(cw->toplevel);
        cw->toplevel = NULL;
    }
    if (cw->xdg_surface) {
        xdg_surface_destroy(cw->xdg_surface);
        cw->xdg_surface = NULL;
    }
    if (cw->surface) {
        wl_surface_destroy(cw->surface);
        cw->surface = NULL;
    }
    cw->configured = false;
    cw->needs_render = false;
}

static void output_destroy_corners(Output *out)
{
    for (int i = 0; i < NUM_CORNERS; ++i)
        corner_destroy(&out->corners[i]);
    out->corners_mapped = false;
}

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface, uint32_t serial)
{
    CornerWin *cw = (CornerWin *)data;
    xdg_surface_ack_configure(xdg_surface, serial);
    cw->configured = true;
    cw->needs_render = true;
    corner_render(cw);
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void toplevel_configure(void *data,
                               struct xdg_toplevel *toplevel,
                               int32_t width,
                               int32_t height,
                               struct wl_array *states)
{
    (void)data;
    (void)toplevel;
    (void)width;
    (void)height;
    (void)states;
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
    (void)toplevel;
    CornerWin *cw = (CornerWin *)data;
    if (cw->output && cw->output->app)
        cw->output->app->running = false;
}

static void toplevel_configure_bounds(void *data,
                                      struct xdg_toplevel *toplevel,
                                      int32_t width,
                                      int32_t height)
{
    (void)data;
    (void)toplevel;
    (void)width;
    (void)height;
}

static void toplevel_wm_capabilities(void *data,
                                     struct xdg_toplevel *toplevel,
                                     struct wl_array *capabilities)
{
    (void)data;
    (void)toplevel;
    (void)capabilities;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities = toplevel_wm_capabilities,
};

static void decoration_configure(void *data,
                                 struct zxdg_toplevel_decoration_v1 *decoration,
                                 uint32_t mode)
{
    (void)data;
    (void)decoration;
    (void)mode;
}

static const struct zxdg_toplevel_decoration_v1_listener decoration_listener = {
    .configure = decoration_configure,
};

static void hints_interactive_resize(void *data,
                                     struct cutefish_window_hints_v1 *hints,
                                     struct wl_surface *surface,
                                     uint32_t active)
{
    (void)data;
    (void)hints;
    (void)surface;
    (void)active;
}

static void hints_work_area(void *data,
                            struct cutefish_window_hints_v1 *hints,
                            const char *output,
                            int32_t x,
                            int32_t y,
                            int32_t width,
                            int32_t height,
                            uint32_t primary)
{
    (void)data;
    (void)hints;
    (void)output;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
    (void)primary;
}

static void hints_fullscreen_reveal(void *data,
                                    struct cutefish_window_hints_v1 *hints,
                                    struct wl_surface *surface,
                                    int32_t offset,
                                    uint32_t duration)
{
    (void)data;
    (void)hints;
    (void)surface;
    (void)offset;
    (void)duration;
}

static const struct cutefish_window_hints_v1_listener hints_listener = {
    .interactive_resize = hints_interactive_resize,
    .work_area = hints_work_area,
    .fullscreen_reveal = hints_fullscreen_reveal,
};

static void frac_scale_preferred(void *data,
                                 struct wp_fractional_scale_v1 *frac,
                                 uint32_t scale120)
{
    (void)frac;
    CornerWin *cw = (CornerWin *)data;
    if (cw->scale120 != scale120) {
        cw->scale120 = scale120;
        if (cw->configured)
            corner_render(cw);
        else
            cw->needs_render = true;
    }
}

static const struct wp_fractional_scale_v1_listener frac_scale_listener = {
    .preferred_scale = frac_scale_preferred,
};

static void apply_body_shape(struct cutefish_window_hints_v1 *hints,
                             struct wl_surface *surface,
                             int size)
{
    const wl_fixed_t s = wl_fixed_from_int(size);
    const wl_fixed_t z = wl_fixed_from_int(0);
    int32_t path_data[] = {
        PATH_CMD_MOVE_TO, z, z,
        PATH_CMD_LINE_TO, s, z,
        PATH_CMD_LINE_TO, s, s,
        PATH_CMD_LINE_TO, z, s,
        PATH_CMD_CLOSE,
    };
    struct wl_array arr;
    wl_array_init(&arr);
    void *dst = wl_array_add(&arr, sizeof(path_data));
    if (dst) {
        memcpy(dst, path_data, sizeof(path_data));
        cutefish_window_hints_v1_set_body_shape(hints, surface, &arr);
    }
    wl_array_release(&arr);
}

static void apply_corner_anchor(struct cutefish_window_hints_v1 *hints,
                                struct wl_surface *surface,
                                const Output *out,
                                CfCornerPos pos)
{
    int32_t ax = out->x;
    int32_t ay = out->y;
    uint32_t anchor = CUTEFISH_WINDOW_HINTS_V1_PLACEMENT_EDGE_TOP_LEFT;
    uint32_t gravity = CUTEFISH_WINDOW_HINTS_V1_PLACEMENT_EDGE_BOTTOM_RIGHT;

    switch (pos) {
    case CF_CORNER_TOP_LEFT:
        ax = out->x;
        ay = out->y;
        anchor = CUTEFISH_WINDOW_HINTS_V1_PLACEMENT_EDGE_TOP_LEFT;
        gravity = CUTEFISH_WINDOW_HINTS_V1_PLACEMENT_EDGE_BOTTOM_RIGHT;
        break;
    case CF_CORNER_TOP_RIGHT:
        ax = out->x + out->width - 1;
        ay = out->y;
        anchor = CUTEFISH_WINDOW_HINTS_V1_PLACEMENT_EDGE_TOP_RIGHT;
        gravity = CUTEFISH_WINDOW_HINTS_V1_PLACEMENT_EDGE_BOTTOM_LEFT;
        break;
    case CF_CORNER_BOTTOM_LEFT:
        ax = out->x;
        ay = out->y + out->height - 1;
        anchor = CUTEFISH_WINDOW_HINTS_V1_PLACEMENT_EDGE_BOTTOM_LEFT;
        gravity = CUTEFISH_WINDOW_HINTS_V1_PLACEMENT_EDGE_TOP_RIGHT;
        break;
    case CF_CORNER_BOTTOM_RIGHT:
        ax = out->x + out->width - 1;
        ay = out->y + out->height - 1;
        anchor = CUTEFISH_WINDOW_HINTS_V1_PLACEMENT_EDGE_BOTTOM_RIGHT;
        gravity = CUTEFISH_WINDOW_HINTS_V1_PLACEMENT_EDGE_TOP_LEFT;
        break;
    }

    cutefish_window_hints_v1_set_placement_anchor(hints, surface, ax, ay, 1, 1, anchor, gravity);
}

static void set_empty_input_region(struct wl_compositor *compositor, struct wl_surface *surface)
{
    struct wl_region *empty = wl_compositor_create_region(compositor);
    if (empty) {
        wl_surface_set_input_region(surface, empty);
        wl_region_destroy(empty);
    }
}

static void output_ensure_corners(Output *out)
{
    App *app = out->app;
    if (!out->active || !app->compositor || !app->subcompositor || !app->shm || !app->wm_base)
        return;

    if (!app->cfg.enabled) {
        if (out->corners_mapped)
            output_destroy_corners(out);
        return;
    }

    if (!out->has_logical_size || out->width <= 0 || out->height <= 0)
        return;

    const bool geom_changed =
        out->corners_mapped &&
        (out->placed_x != out->x || out->placed_y != out->y ||
         out->placed_w != out->width || out->placed_h != out->height);

    if (geom_changed)
        output_destroy_corners(out);

    if (out->corners_mapped)
        return;

    out->placed_x = out->x;
    out->placed_y = out->y;
    out->placed_w = out->width;
    out->placed_h = out->height;
    out->corners_mapped = true;

    for (int i = 0; i < NUM_CORNERS; ++i) {
        CornerWin *cw = &out->corners[i];
        memset(cw, 0, sizeof(*cw));
        cw->output = out;
        cw->pos = (CfCornerPos)i;

        /* 1x1 logical pixel parent surface pinned to the extreme output corner */
        cw->surface = wl_compositor_create_surface(app->compositor);
        if (!cw->surface)
            continue;
        set_empty_input_region(app->compositor, cw->surface);

        /* Child subsurface carries the full 64x64 squircle corner mask */
        cw->mask_surface = wl_compositor_create_surface(app->compositor);
        if (!cw->mask_surface) {
            corner_destroy(cw);
            continue;
        }
        set_empty_input_region(app->compositor, cw->mask_surface);

        cw->subsurface = wl_subcompositor_get_subsurface(
            app->subcompositor, cw->mask_surface, cw->surface);
        if (!cw->subsurface) {
            corner_destroy(cw);
            continue;
        }
        wl_subsurface_set_desync(cw->subsurface);

        int32_t sub_x = 0;
        int32_t sub_y = 0;
        if (cw->pos == CF_CORNER_TOP_RIGHT || cw->pos == CF_CORNER_BOTTOM_RIGHT)
            sub_x = -(CORNER_LOGICAL_SIZE - 1);
        if (cw->pos == CF_CORNER_BOTTOM_LEFT || cw->pos == CF_CORNER_BOTTOM_RIGHT)
            sub_y = -(CORNER_LOGICAL_SIZE - 1);
        wl_subsurface_set_position(cw->subsurface, sub_x, sub_y);

        if (app->viewporter) {
            cw->viewport = wp_viewporter_get_viewport(app->viewporter, cw->mask_surface);
            if (cw->viewport)
                wp_viewport_set_destination(cw->viewport, CORNER_LOGICAL_SIZE, CORNER_LOGICAL_SIZE);
        }

        if (app->frac_scale_mgr) {
            cw->frac_scale = wp_fractional_scale_manager_v1_get_fractional_scale(
                app->frac_scale_mgr, cw->mask_surface);
            if (cw->frac_scale)
                wp_fractional_scale_v1_add_listener(cw->frac_scale, &frac_scale_listener, cw);
        }

        cw->xdg_surface = xdg_wm_base_get_xdg_surface(app->wm_base, cw->surface);
        if (!cw->xdg_surface) {
            corner_destroy(cw);
            continue;
        }
        xdg_surface_add_listener(cw->xdg_surface, &xdg_surface_listener, cw);

        cw->toplevel = xdg_surface_get_toplevel(cw->xdg_surface);
        if (!cw->toplevel) {
            corner_destroy(cw);
            continue;
        }
        xdg_toplevel_add_listener(cw->toplevel, &toplevel_listener, cw);
        xdg_toplevel_set_app_id(cw->toplevel, "cutefish-cornersd");
        xdg_toplevel_set_title(cw->toplevel, "Cutefish Corners Overlay");
        xdg_toplevel_set_min_size(cw->toplevel, 1, 1);
        xdg_toplevel_set_max_size(cw->toplevel, 1, 1);

        if (app->decoration_mgr) {
            cw->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
                app->decoration_mgr, cw->toplevel);
            if (cw->decoration) {
                zxdg_toplevel_decoration_v1_add_listener(cw->decoration, &decoration_listener, cw);
                zxdg_toplevel_decoration_v1_set_mode(
                    cw->decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
            }
        }

        if (app->window_hints) {
            cutefish_window_hints_v1_set_skip_taskbar(app->window_hints, cw->surface, 1);
            cutefish_window_hints_v1_set_shadow(app->window_hints, cw->surface, 0);
            cutefish_window_hints_v1_set_level(
                app->window_hints, cw->surface, CUTEFISH_WINDOW_HINTS_V1_LEVEL_ABOVE_DOCK);
            apply_body_shape(app->window_hints, cw->surface, 1);
            apply_corner_anchor(app->window_hints, cw->surface, out, cw->pos);
        }

        xdg_surface_set_window_geometry(cw->xdg_surface, 0, 0, 1, 1);
        wl_surface_commit(cw->surface);
    }
}

static void app_update_all_outputs(App *app)
{
    for (int i = 0; i < MAX_OUTPUTS; ++i) {
        Output *out = &app->outputs[i];
        if (!out->active)
            continue;
        output_ensure_corners(out);
        if (out->corners_mapped && app->cfg.enabled) {
            for (int c = 0; c < NUM_CORNERS; ++c)
                corner_render(&out->corners[c]);
        }
    }
}

/* ---- xdg_output listener ---- */

static void xdg_output_logical_position(void *data,
                                        struct zxdg_output_v1 *xdg_output,
                                        int32_t x,
                                        int32_t y)
{
    (void)xdg_output;
    Output *out = (Output *)data;
    out->x = x;
    out->y = y;
    out->has_logical_pos = true;
}

static void xdg_output_logical_size(void *data,
                                    struct zxdg_output_v1 *xdg_output,
                                    int32_t width,
                                    int32_t height)
{
    (void)xdg_output;
    Output *out = (Output *)data;
    out->width = width;
    out->height = height;
    out->has_logical_size = true;
}

static void xdg_output_done(void *data, struct zxdg_output_v1 *xdg_output)
{
    (void)xdg_output;
    Output *out = (Output *)data;
    output_ensure_corners(out);
}

static void xdg_output_name(void *data, struct zxdg_output_v1 *xdg_output, const char *name)
{
    (void)data;
    (void)xdg_output;
    (void)name;
}

static void xdg_output_description(void *data, struct zxdg_output_v1 *xdg_output, const char *desc)
{
    (void)data;
    (void)xdg_output;
    (void)desc;
}

static const struct zxdg_output_v1_listener xdg_output_listener = {
    .logical_position = xdg_output_logical_position,
    .logical_size = xdg_output_logical_size,
    .done = xdg_output_done,
    .name = xdg_output_name,
    .description = xdg_output_description,
};

/* ---- wl_output listener ---- */

static void output_geometry(void *data,
                            struct wl_output *wl_output,
                            int32_t x,
                            int32_t y,
                            int32_t phys_w,
                            int32_t phys_h,
                            int32_t subpixel,
                            const char *make,
                            const char *model,
                            int32_t transform)
{
    (void)wl_output;
    (void)phys_w;
    (void)phys_h;
    (void)subpixel;
    (void)make;
    (void)model;
    (void)transform;
    Output *out = (Output *)data;
    if (!out->has_logical_pos) {
        out->x = x;
        out->y = y;
    }
}

static void output_mode(void *data,
                        struct wl_output *wl_output,
                        uint32_t flags,
                        int32_t width,
                        int32_t height,
                        int32_t refresh)
{
    (void)wl_output;
    (void)refresh;
    Output *out = (Output *)data;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && !out->xdg_output) {
        int32_t s = out->wl_scale > 0 ? out->wl_scale : 1;
        out->width = width / s;
        out->height = height / s;
        out->has_logical_size = true;
    }
}

static void output_done(void *data, struct wl_output *wl_output)
{
    (void)wl_output;
    Output *out = (Output *)data;
    if (!out->xdg_output)
        output_ensure_corners(out);
    else if (out->corners_mapped) {
        for (int c = 0; c < NUM_CORNERS; ++c)
            corner_render(&out->corners[c]);
    }
}

static void output_scale(void *data, struct wl_output *wl_output, int32_t factor)
{
    (void)wl_output;
    Output *out = (Output *)data;
    out->wl_scale = factor > 0 ? factor : 1;
}

static void output_name(void *data, struct wl_output *wl_output, const char *name)
{
    (void)data;
    (void)wl_output;
    (void)name;
}

static void output_description(void *data, struct wl_output *wl_output, const char *desc)
{
    (void)data;
    (void)wl_output;
    (void)desc;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

static void bind_xdg_output(App *app, Output *out)
{
    if (!app->xdg_output_mgr || !out->wl_output || out->xdg_output)
        return;
    out->xdg_output = zxdg_output_manager_v1_get_xdg_output(app->xdg_output_mgr, out->wl_output);
    if (out->xdg_output)
        zxdg_output_v1_add_listener(out->xdg_output, &xdg_output_listener, out);
}

static void output_destroy(Output *out)
{
    output_destroy_corners(out);
    if (out->xdg_output) {
        zxdg_output_v1_destroy(out->xdg_output);
        out->xdg_output = NULL;
    }
    if (out->wl_output) {
        wl_output_destroy(out->wl_output);
        out->wl_output = NULL;
    }
    out->active = false;
    out->has_logical_pos = false;
    out->has_logical_size = false;
}

/* ---- xdg_wm_base listener ---- */

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

/* ---- registry listener ---- */

static void registry_global(void *data,
                            struct wl_registry *registry,
                            uint32_t name,
                            const char *interface,
                            uint32_t version)
{
    App *app = (App *)data;

    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        uint32_t v = version < 4 ? version : 4;
        app->compositor = (struct wl_compositor *)wl_registry_bind(
            registry, name, &wl_compositor_interface, v);
    } else if (strcmp(interface, wl_subcompositor_interface.name) == 0) {
        app->subcompositor = (struct wl_subcompositor *)wl_registry_bind(
            registry, name, &wl_subcompositor_interface, 1);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        app->shm = (struct wl_shm *)wl_registry_bind(registry, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        uint32_t v = version < 6 ? version : 6;
        app->wm_base = (struct xdg_wm_base *)wl_registry_bind(
            registry, name, &xdg_wm_base_interface, v);
        xdg_wm_base_add_listener(app->wm_base, &wm_base_listener, app);
    } else if (strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0) {
        app->decoration_mgr = (struct zxdg_decoration_manager_v1 *)wl_registry_bind(
            registry, name, &zxdg_decoration_manager_v1_interface, 1);
    } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
        uint32_t v = version < 3 ? version : 3;
        app->xdg_output_mgr = (struct zxdg_output_manager_v1 *)wl_registry_bind(
            registry, name, &zxdg_output_manager_v1_interface, v);
        for (int i = 0; i < MAX_OUTPUTS; ++i) {
            if (app->outputs[i].active)
                bind_xdg_output(app, &app->outputs[i]);
        }
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
        app->viewporter = (struct wp_viewporter *)wl_registry_bind(
            registry, name, &wp_viewporter_interface, 1);
    } else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        app->frac_scale_mgr = (struct wp_fractional_scale_manager_v1 *)wl_registry_bind(
            registry, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (strcmp(interface, cutefish_window_hints_v1_interface.name) == 0) {
        app->window_hints = (struct cutefish_window_hints_v1 *)wl_registry_bind(
            registry, name, &cutefish_window_hints_v1_interface, 1);
        cutefish_window_hints_v1_add_listener(app->window_hints, &hints_listener, app);
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        for (int i = 0; i < MAX_OUTPUTS; ++i) {
            if (!app->outputs[i].active) {
                Output *out = &app->outputs[i];
                memset(out, 0, sizeof(*out));
                out->active = true;
                out->app = app;
                out->registry_name = name;
                out->wl_scale = 1;
                uint32_t v = version < 4 ? version : 4;
                out->wl_output = (struct wl_output *)wl_registry_bind(
                    registry, name, &wl_output_interface, v);
                wl_output_add_listener(out->wl_output, &output_listener, out);
                bind_xdg_output(app, out);
                break;
            }
        }
    }
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)registry;
    App *app = (App *)data;
    for (int i = 0; i < MAX_OUTPUTS; ++i) {
        if (app->outputs[i].active && app->outputs[i].registry_name == name) {
            output_destroy(&app->outputs[i]);
            break;
        }
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

/* ---- control socket ---- */

static bool try_ping_existing_instance(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return false;
    }
    strcpy(addr.sun_path, path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    const char *msg = "PING\n";
    (void)write(fd, msg, strlen(msg));

    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    char buf[64] = {0};
    bool alive = false;
    if (poll(&pfd, 1, 300) > 0) {
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        if (n > 0 && strncmp(buf, "PONG", 4) == 0)
            alive = true;
    }
    close(fd);
    return alive;
}

static int setup_listen_socket(const char *path)
{
    unlink(path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    strcpy(addr.sun_path, path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    chmod(path, 0600);

    if (listen(fd, MAX_CLIENTS) != 0) {
        close(fd);
        unlink(path);
        return -1;
    }
    return fd;
}

static void send_str(int fd, const char *s)
{
    size_t len = strlen(s);
    while (len > 0) {
        ssize_t n = send(fd, s, len, MSG_NOSIGNAL);
        if (n <= 0)
            break;
        s += n;
        len -= (size_t)n;
    }
}

static void apply_kv_tokens(App *app, char *args, bool *changed)
{
    char *save = NULL;
    for (char *tok = strtok_r(args, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq)
            continue;
        *eq = '\0';
        const char *k = tok;
        const char *v = eq + 1;

        if (strcmp(k, "radius") == 0) {
            char *end = NULL;
            double r = strtod(v, &end);
            if (end && end != v && fabs(r - app->cfg.radius) > 0.001) {
                app->cfg.radius = r;
                *changed = true;
            }
        } else if (strcmp(k, "enabled") == 0) {
            bool en = (strcmp(v, "1") == 0 || strcmp(v, "true") == 0);
            if (en != app->cfg.enabled) {
                app->cfg.enabled = en;
                *changed = true;
            }
        } else if (strcmp(k, "continuous") == 0) {
            bool cont = (strcmp(v, "1") == 0 || strcmp(v, "true") == 0);
            if (cont != app->cfg.continuous) {
                app->cfg.continuous = cont;
                *changed = true;
            }
        }
    }
    cf_config_clamp(&app->cfg);
}

static void handle_command(App *app, int fd, char *line)
{
    if (strcmp(line, "PING") == 0) {
        send_str(fd, "PONG\n");
    } else if (strcmp(line, "GET") == 0) {
        char resp[128];
        snprintf(resp, sizeof(resp), "OK enabled=%d radius=%.2f continuous=%d\n",
                 app->cfg.enabled ? 1 : 0, app->cfg.radius, app->cfg.continuous ? 1 : 0);
        send_str(fd, resp);
    } else if (strncmp(line, "SET ", 4) == 0) {
        bool changed = false;
        apply_kv_tokens(app, line + 4, &changed);
        if (changed)
            app_update_all_outputs(app);
        char resp[128];
        snprintf(resp, sizeof(resp), "OK enabled=%d radius=%.2f continuous=%d\n",
                 app->cfg.enabled ? 1 : 0, app->cfg.radius, app->cfg.continuous ? 1 : 0);
        send_str(fd, resp);
    } else if (strncmp(line, "APPLY ", 6) == 0) {
        bool changed = false;
        apply_kv_tokens(app, line + 6, &changed);
        if (changed)
            app_update_all_outputs(app);
        cf_config_save(&app->cfg);
        char resp[128];
        snprintf(resp, sizeof(resp), "OK enabled=%d radius=%.2f continuous=%d\n",
                 app->cfg.enabled ? 1 : 0, app->cfg.radius, app->cfg.continuous ? 1 : 0);
        send_str(fd, resp);
    } else if (strcmp(line, "SAVE") == 0) {
        send_str(fd, cf_config_save(&app->cfg) ? "OK\n" : "ERR save\n");
    } else if (strcmp(line, "RELOAD") == 0) {
        cf_config_load(&app->cfg);
        app_update_all_outputs(app);
        char resp[128];
        snprintf(resp, sizeof(resp), "OK enabled=%d radius=%.2f continuous=%d\n",
                 app->cfg.enabled ? 1 : 0, app->cfg.radius, app->cfg.continuous ? 1 : 0);
        send_str(fd, resp);
    } else if (strcmp(line, "QUIT") == 0) {
        send_str(fd, "OK\n");
        app->running = false;
    } else {
        send_str(fd, "ERR unknown\n");
    }
}

static void client_close(ClientConn *c)
{
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    c->len = 0;
}

static void client_read(App *app, ClientConn *c)
{
    ssize_t n = read(c->fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len);
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        client_close(c);
        return;
    }
    c->len += (size_t)n;
    c->buf[c->len] = '\0';

    char *start = c->buf;
    char *nl;
    while ((nl = strchr(start, '\n')) != NULL) {
        *nl = '\0';
        if (nl > start && nl[-1] == '\r')
            nl[-1] = '\0';
        if (start[0] != '\0')
            handle_command(app, c->fd, start);
        start = nl + 1;
    }

    size_t rem = strlen(start);
    if (rem > 0 && start != c->buf)
        memmove(c->buf, start, rem + 1);
    c->len = rem;
    if (c->len >= sizeof(c->buf) - 1)
        c->len = 0;
}

static void app_cleanup(App *app)
{
    for (int i = 0; i < MAX_CLIENTS; ++i)
        client_close(&app->clients[i]);

    if (app->listen_fd >= 0) {
        close(app->listen_fd);
        app->listen_fd = -1;
    }
    if (app->sock_path[0]) {
        unlink(app->sock_path);
        app->sock_path[0] = '\0';
    }

    for (int i = 0; i < MAX_OUTPUTS; ++i) {
        if (app->outputs[i].active)
            output_destroy(&app->outputs[i]);
    }

    if (app->window_hints)
        cutefish_window_hints_v1_destroy(app->window_hints);
    if (app->frac_scale_mgr)
        wp_fractional_scale_manager_v1_destroy(app->frac_scale_mgr);
    if (app->viewporter)
        wp_viewporter_destroy(app->viewporter);
    if (app->xdg_output_mgr)
        zxdg_output_manager_v1_destroy(app->xdg_output_mgr);
    if (app->decoration_mgr)
        zxdg_decoration_manager_v1_destroy(app->decoration_mgr);
    if (app->wm_base)
        xdg_wm_base_destroy(app->wm_base);
    if (app->shm)
        wl_shm_destroy(app->shm);
    if (app->subcompositor)
        wl_subcompositor_destroy(app->subcompositor);
    if (app->compositor)
        wl_compositor_destroy(app->compositor);
    if (app->registry)
        wl_registry_destroy(app->registry);
    if (app->display)
        wl_display_disconnect(app->display);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: cutefish-cornersd\n"
                   "Ultra-light Wayland daemon drawing native Cutefish squircle display corners.\n");
            return 0;
        }
    }

    App app;
    memset(&app, 0, sizeof(app));
    app.listen_fd = -1;
    app.running = true;
    for (int i = 0; i < MAX_CLIENTS; ++i)
        app.clients[i].fd = -1;

    cf_config_load(&app.cfg);

    if (cf_socket_path(app.sock_path, sizeof(app.sock_path)) < 0) {
        fprintf(stderr, "cutefish-cornersd: cannot determine control socket path\n");
        return 1;
    }

    if (try_ping_existing_instance(app.sock_path)) {
        /* Already running; nothing to do */
        return 0;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    app.display = wl_display_connect(NULL);
    if (!app.display) {
        fprintf(stderr, "cutefish-cornersd: cannot connect to Wayland display\n");
        return 1;
    }

    app.listen_fd = setup_listen_socket(app.sock_path);
    if (app.listen_fd < 0) {
        fprintf(stderr, "cutefish-cornersd: cannot create control socket %s: %s\n",
                app.sock_path, strerror(errno));
        app_cleanup(&app);
        return 1;
    }

    app.registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(app.registry, &registry_listener, &app);
    wl_display_roundtrip(app.display);
    wl_display_roundtrip(app.display);

    if (!app.compositor || !app.subcompositor || !app.shm || !app.wm_base) {
        fprintf(stderr, "cutefish-cornersd: compositor missing required Wayland globals\n");
        app_cleanup(&app);
        return 1;
    }

    app_update_all_outputs(&app);
    wl_display_flush(app.display);

    const int wl_fd = wl_display_get_fd(app.display);

    while (app.running && !g_quit_flag) {
        if (g_reload_flag) {
            g_reload_flag = 0;
            cf_config_load(&app.cfg);
            app_update_all_outputs(&app);
        }

        /* Retry any corner render that waited on a busy shm buffer */
        for (int i = 0; i < MAX_OUTPUTS; ++i) {
            if (!app.outputs[i].active || !app.outputs[i].corners_mapped)
                continue;
            for (int c = 0; c < NUM_CORNERS; ++c) {
                if (app.outputs[i].corners[c].needs_render && app.outputs[i].corners[c].configured)
                    corner_render(&app.outputs[i].corners[c]);
            }
        }

        while (wl_display_prepare_read(app.display) != 0)
            wl_display_dispatch_pending(app.display);

        if (wl_display_flush(app.display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(app.display);
            break;
        }

        struct pollfd pfds[2 + MAX_CLIENTS];
        int nfds = 0;
        pfds[nfds].fd = wl_fd;
        pfds[nfds].events = POLLIN;
        ++nfds;

        int listen_idx = nfds;
        pfds[nfds].fd = app.listen_fd;
        pfds[nfds].events = POLLIN;
        ++nfds;

        int client_map[MAX_CLIENTS];
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            if (app.clients[i].fd >= 0) {
                client_map[nfds] = i;
                pfds[nfds].fd = app.clients[i].fd;
                pfds[nfds].events = POLLIN;
                ++nfds;
            }
        }

        int ret = poll(pfds, (nfds_t)nfds, -1);
        if (ret < 0) {
            wl_display_cancel_read(app.display);
            if (errno == EINTR)
                continue;
            break;
        }

        if (pfds[0].revents & POLLIN) {
            if (wl_display_read_events(app.display) < 0)
                break;
            wl_display_dispatch_pending(app.display);
        } else {
            wl_display_cancel_read(app.display);
        }

        if (pfds[0].revents & (POLLHUP | POLLERR))
            break;

        if (pfds[listen_idx].revents & POLLIN) {
            for (;;) {
                int cfd = accept4(app.listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (cfd < 0)
                    break;
                bool placed = false;
                for (int i = 0; i < MAX_CLIENTS; ++i) {
                    if (app.clients[i].fd < 0) {
                        app.clients[i].fd = cfd;
                        app.clients[i].len = 0;
                        placed = true;
                        break;
                    }
                }
                if (!placed)
                    close(cfd);
            }
        }

        for (int p = listen_idx + 1; p < nfds; ++p) {
            if (pfds[p].revents & (POLLIN | POLLHUP | POLLERR)) {
                ClientConn *c = &app.clients[client_map[p]];
                if (pfds[p].revents & POLLIN)
                    client_read(&app, c);
                if (pfds[p].revents & (POLLHUP | POLLERR))
                    client_close(c);
            }
        }
    }

    app_cleanup(&app);
    return 0;
}
