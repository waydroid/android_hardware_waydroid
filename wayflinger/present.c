#define _GNU_SOURCE
#include "seat.h"
#include "source.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#ifdef __ANDROID__
#include <android/log.h>
#include <fractional-scale-v1-client-protocol.h>
#include <viewporter-client-protocol.h>
#include "xdg-shell-client-protocol.h"
#else
#include "xdg-shell.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#endif

enum { SLOT_COUNT = 3 };

struct slot {
    struct wl_buffer *buffer;
    uint32_t *pixels;
    size_t bytes;
    uint64_t generation;
    unsigned frame;
};

struct presenter {
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *shell;
    struct wl_surface *surface;
    struct wl_callback *callback;
    struct wp_viewporter *viewporter;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_manager_v1 *scale_manager;
    struct wp_fractional_scale_v1 *fractional;
    uint32_t scale;
    struct extent logical;
    struct slot slots[SLOT_COUNT];
    struct scene scene;
    struct extent proposed;
    struct seat seat;
    struct seat_target target;
    unsigned frame;
    bool closing;
};

static unsigned busy(const struct presenter *p)
{
    unsigned count = 0;
    for (size_t i = 0; i < SLOT_COUNT; i++)
        count += p->slots[i].frame != 0;
    return count;
}

static void released(void *data, struct wl_buffer *buffer)
{
    struct slot *slot = data;
    printf("release %u\n", slot->frame);
    slot->frame = 0;
}

static void discard(struct slot *slot)
{
    if (slot->buffer)
        wl_buffer_destroy(slot->buffer);
    if (slot->pixels)
        munmap(slot->pixels, slot->bytes);
    *slot = (struct slot){0};
}

static int allocate(struct presenter *p, struct slot *slot)
{
    static const struct wl_buffer_listener listener = {released};
    discard(slot);
    int w = p->scene.size.width, h = p->scene.size.height;
    int bytes = w * h * 4;
    int fd = memfd_create("wayflinger", MFD_CLOEXEC);
    if (fd < 0)
        return -errno;
    if (ftruncate(fd, bytes)) {
        int error = errno;
        close(fd);
        return -error;
    }
    void *pixels = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) {
        int error = errno;
        close(fd);
        return -error;
    }
    slot->pixels = pixels;
    slot->bytes = bytes;
    struct wl_shm_pool *pool = wl_shm_create_pool(p->shm, fd, bytes);
    close(fd);
    if (!pool)
        return -ENOMEM;
    slot->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    if (!slot->buffer)
        return -ENOMEM;
    wl_buffer_add_listener(slot->buffer, &listener, slot);
    slot->generation = p->scene.generation;
    return 0;
}

static void ready(void *data, struct wl_callback *cb, uint32_t time)
{
    struct presenter *p = data;
    wl_callback_destroy(cb);
    p->callback = NULL;
}

static int draw(struct presenter *p, const struct source *source)
{
    static const struct wl_callback_listener listener = {ready};
    if (!p->scene.generation || p->callback || p->closing)
        return 0;
    struct slot *slot = NULL;
    for (size_t i = 0; i < SLOT_COUNT; i++) {
        if (!p->slots[i].frame) {
            slot = &p->slots[i];
            break;
        }
    }
    if (!slot)
        return 0;
    int status = source->update(&p->scene);
    if (status)
        return status == -EAGAIN ? 0 : status;
    if (slot->generation != p->scene.generation) {
        status = allocate(p, slot);
        if (status)
            return status;
    }
    (source->render ? source->render : scene_render)(&p->scene, slot->pixels);
    scene_clear(&p->scene);
    p->callback = wl_surface_frame(p->surface);
    if (!p->callback)
        return -ENOMEM;
    wl_callback_add_listener(p->callback, &listener, p);
    if (p->viewport)
        wp_viewport_set_destination(p->viewport, p->logical.width, p->logical.height);
    wl_surface_attach(p->surface, slot->buffer, 0, 0);
    struct extent size = p->scene.size;
    wl_surface_damage(p->surface, 0, 0, p->logical.width, p->logical.height);
    wl_surface_commit(p->surface);
    p->target.surface = p->logical;
    p->target.pixels = size;
    slot->frame = ++p->frame;
    printf("commit %u %dx%d busy=%u\n", slot->frame, size.width, size.height, busy(p));
    return 0;
}

static void configure_size(struct presenter *p, struct extent logical, uint32_t scale)
{
    struct extent pixels;
    if (!scene_buffer_size(logical, scale, &pixels))
        return;
    uint64_t generation = p->scene.generation;
    if (!scene_configure(&p->scene, pixels))
        return;
    if (generation == p->scene.generation &&
        (logical.width != p->logical.width || logical.height != p->logical.height))
        p->scene.generation++;
    p->logical = logical;
    p->scale = scale;
#ifdef __ANDROID__
    if (generation != p->scene.generation)
        __android_log_print(ANDROID_LOG_INFO, "Wayflinger",
                            "surface %dx%d scale %u/120 buffer %dx%d",
                            logical.width, logical.height, scale, pixels.width, pixels.height);
#endif
}

static void preferred_scale(void *data, struct wp_fractional_scale_v1 *object, uint32_t scale)
{
    struct presenter *p = data;
    if (!scale || scale > 960 || scale == p->scale)
        return;
    if (p->scene.generation)
        configure_size(p, p->logical, scale);
    else
        p->scale = scale;
}

static void configure(void *data, struct xdg_surface *xdg, uint32_t serial)
{
    struct presenter *p = data;
    if (p->closing)
        return;
    xdg_surface_ack_configure(xdg, serial);
    struct extent size = p->logical;
    if (p->proposed.width > 0)
        size.width = p->proposed.width;
    if (p->proposed.height > 0)
        size.height = p->proposed.height;
    configure_size(p, size, p->scale);
}

static void resize(void *data, struct xdg_toplevel *top, int32_t w, int32_t h,
                   struct wl_array *states)
{
    struct presenter *p = data;
    p->proposed = (struct extent){w, h};
}

static void stop(void *data, struct xdg_toplevel *top)
{
    struct presenter *p = data;
    if (p->closing)
        return;
    p->closing = true;
    printf("close busy=%u\n", busy(p));
    wl_surface_attach(p->surface, NULL, 0, 0);
    wl_surface_commit(p->surface);
}

static void ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    xdg_wm_base_pong(base, serial);
}

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *type, uint32_t version)
{
    struct presenter *p = data;
    if (p->target.display.width && !p->seat.handle && !strcmp(type, "wl_seat"))
        seat_bind(&p->seat, registry, name);
    if (p->target.display.width && !strcmp(type, "wp_viewporter"))
        p->viewporter = wl_registry_bind(registry, name, &wp_viewporter_interface, 1);
    if (p->target.display.width && !strcmp(type, "wp_fractional_scale_manager_v1"))
        p->scale_manager = wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1);
    if (!strcmp(type, "wl_compositor"))
        p->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
    if (!strcmp(type, "wl_shm"))
        p->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    if (!strcmp(type, "xdg_wm_base"))
        p->shell = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
}

static void removed(void *data, struct wl_registry *registry, uint32_t name)
{
    struct presenter *p = data;
    if (name == p->seat.name)
        seat_close(&p->seat);
}

static int run(struct presenter *p, struct wl_display *display, struct source *source)
{
    while (!p->closing || busy(p)) {
        unsigned previous = p->frame;
        int status = draw(p, source);
        if (status)
            return status;
        if (previous != p->frame && source->submitted && !source->submitted(p->frame))
            stop(p, NULL);
        struct pollfd fds[] = {{wl_display_get_fd(display), POLLIN, 0}, {source->fd, POLLIN, 0}};
        if (wl_display_flush(display) < 0) {
            if (errno != EAGAIN)
                return -errno;
            fds[0].events |= POLLOUT;
        }
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
            return -EPIPE;
        if ((fds[0].revents & POLLIN) && wl_display_dispatch(display) < 0)
            return -errno;
        if (fds[1].revents && !source->dispatch())
            stop(p, NULL);
    }
    return 0;
}

int present(struct source source, uint64_t task)
{
    static const struct wl_registry_listener globals = {global, removed};
    static const struct xdg_wm_base_listener pings = {ping};
    static const struct xdg_surface_listener configs = {configure};
    static const struct xdg_toplevel_listener events = {.configure = resize, .close = stop};
    static const struct wp_fractional_scale_v1_listener scales = {preferred_scale};
    struct presenter p = {.scene = {.task = task}, .logical = {640, 480}, .scale = 120};
    p.target.display = source.input;
    struct wl_display *display = wl_display_connect(NULL);
    if (!display)
        return 1;
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &globals, &p);
    if (wl_display_roundtrip(display) < 0 || !p.compositor || !p.shell || !p.shm)
        return 1;
    xdg_wm_base_add_listener(p.shell, &pings, &p);
    p.surface = wl_compositor_create_surface(p.compositor);
    wl_surface_set_user_data(p.surface, &p.target);
    if (p.scale_manager && p.viewporter) {
        p.viewport = wp_viewporter_get_viewport(p.viewporter, p.surface);
        p.fractional = wp_fractional_scale_manager_v1_get_fractional_scale(p.scale_manager, p.surface);
        wp_fractional_scale_v1_add_listener(p.fractional, &scales, &p);
    }
    struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(p.shell, p.surface);
    xdg_surface_add_listener(xdg, &configs, &p);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(xdg);
    xdg_toplevel_add_listener(top, &events, &p);
    xdg_toplevel_set_app_id(top, "waydroid.wayflinger");
    xdg_toplevel_set_title(top, "Waydroid presenter probe");
    wl_surface_commit(p.surface);
    int status = run(&p, display, &source);
    if (status)
        fprintf(stderr, "present: %s\n", strerror(-status));
    scene_clear(&p.scene);
    seat_close(&p.seat);
    if (source.close)
        source.close();
    if (p.callback)
        wl_callback_destroy(p.callback);
    for (size_t i = 0; i < SLOT_COUNT; i++)
        discard(&p.slots[i]);
    xdg_toplevel_destroy(top);
    xdg_surface_destroy(xdg);
    if (p.fractional)
        wp_fractional_scale_v1_destroy(p.fractional);
    if (p.viewport)
        wp_viewport_destroy(p.viewport);
    if (p.scale_manager)
        wp_fractional_scale_manager_v1_destroy(p.scale_manager);
    if (p.viewporter)
        wp_viewporter_destroy(p.viewporter);
    wl_surface_destroy(p.surface);
    xdg_wm_base_destroy(p.shell);
    wl_shm_destroy(p.shm);
    wl_compositor_destroy(p.compositor);
    wl_registry_destroy(registry);
    wl_display_flush(display);
    wl_display_disconnect(display);
    return status != 0;
}
