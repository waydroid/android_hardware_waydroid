#pragma once
#include "scene.h"
#include <wayland-client.h>

enum seat_action { SEAT_DOWN, SEAT_MOVE, SEAT_UP, SEAT_CANCEL };

enum mouse_action { MOUSE_HOVER, MOUSE_EXIT, MOUSE_PRESS, MOUSE_DRAG, MOUSE_RELEASE, MOUSE_CANCEL,
                    MOUSE_SCROLL };

// Buttons and modifiers use Android's bits. "button" is the one that changed.
struct mouse_event {
    enum mouse_action action;
    int x, y;
    uint32_t button, buttons, meta;
    float horizontal, vertical;
};

struct seat_point {
    int id, x, y;
};

// Each root surface owns the mapping from its most recent commit.
struct seat_target {
    struct extent display, surface, pixels;
    void *data;
    bool (*touch)(void *, enum seat_action, int index, const struct seat_point *, int count);
    bool (*key_target)(void *, bool focused);
    bool (*mouse)(void *, const struct mouse_event *);
};

struct seat {
    struct wl_seat *handle;
    struct wl_touch *touch;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    uint32_t name, serial, press_serial;
    struct seat_target *pointer_focus, *keyboard_focus, *gesture;
    int x, y;
    uint32_t buttons;
    float wheel[2];
    int mouse_x, mouse_y;
    int touch_fd, key_fd, pointer_fd;
    struct { bool active; int64_t id; int x, y; } slots[10];
    bool keys[768], super[2];
    int64_t used;  // last press, in seconds since boot
};

// Converts a surface position to Android's display. False outside the picture.
bool seat_map(const struct seat_target *, int *x, int *y);
// A held primary button whose pointer has left the surface.
bool seat_left_surface(const struct seat *);
// Wakes Android when the user comes back to a window.
void seat_wake(struct seat *);
// Ends a touch the host will not finish.
void seat_cancel_touch(struct seat *);
void seat_bind(struct seat *, struct wl_registry *, uint32_t name);
void seat_forget(struct seat *, struct seat_target *);
void seat_close(struct seat *);
