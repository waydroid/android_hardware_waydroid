// Keep a virtual pointer attached while swaymsg drives the headless seat.
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

static const struct wl_interface pointer = {"zwlr_virtual_pointer_v1", 1, 0, NULL, 0, NULL};
static const struct wl_interface *types[] = {&wl_seat_interface, &pointer};
static const struct wl_message create = {"create_virtual_pointer", "?on", types};
static const struct wl_interface manager = {"zwlr_virtual_pointer_manager_v1", 1, 1, &create, 0, NULL};
static struct wl_proxy *device;

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *type, uint32_t version)
{
    if (!strcmp(type, manager.name)) {
        struct wl_proxy *proxy = wl_registry_bind(registry, name, &manager, 1);
        device = wl_proxy_marshal_constructor(proxy, 0, &pointer, NULL, NULL);
    }
}

static void removed(void *data, struct wl_registry *registry, uint32_t name) {}

int main(void)
{
    static const struct wl_registry_listener listener = {global, removed};
    struct wl_display *display = wl_display_connect(NULL);
    if (!display)
        return 1;
    wl_registry_add_listener(wl_display_get_registry(display), &listener, NULL);
    if (wl_display_roundtrip(display) < 0 || !device || wl_display_roundtrip(display) < 0)
        return 1;
    sleep(8);
    wl_display_disconnect(display);
}
