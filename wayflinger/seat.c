#include "seat.h"
#include <errno.h>
#include <stdio.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TOUCH "/dev/input/wl_touch_events"
#define KEYBOARD "/dev/input/wl_keyboard_events"
#define POINTER "/dev/input/wl_pointer_events"
#define EVENT(t, c, v) {.type = t, .code = c, .value = v}

// Android init also opens the device for reading during boot.
static int open_pipe(const char *path)
{
    if (mkfifo(path, 0600) && errno != EEXIST) {
        perror(path);
        return -1;
    }
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISFIFO(st.st_mode) || st.st_uid != getuid()) {
        fprintf(stderr, "Invalid input FIFO %s\n", path);
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

// Card connections each bind a seat; they share one FIFO per device.
struct shared_pipe {
    const char *path;
    int fd, users;
};
static struct shared_pipe touch_pipe = {TOUCH, -1, 0}, key_pipe = {KEYBOARD, -1, 0},
                          pointer_pipe = {POINTER, -1, 0};

static int acquire_pipe(struct shared_pipe *p)
{
    if (!p->users) {
        p->fd = open_pipe(p->path);
        if (p->fd < 0)
            return -1;
    }
    p->users++;
    return p->fd;
}

static void release_pipe(struct shared_pipe *p, int fd)
{
    if (fd < 0 || fd != p->fd || --p->users)
        return;
    unlink(p->path);
    close(p->fd);
    p->fd = -1;
}

static bool send_events(int fd, struct input_event *events, size_t count)
{
    if (fd < 0)
        return false;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    for (size_t i = 0; i < count; ++i) {
        events[i].time.tv_sec = now.tv_sec;
        events[i].time.tv_usec = now.tv_nsec / 1000;
    }
    size_t bytes = count * sizeof(*events);
    ssize_t sent;
    do {
        sent = write(fd, events, bytes);
    } while (sent < 0 && errno == EINTR);
    return sent == (ssize_t)bytes;
}

static bool fifo_contact(struct seat *s, int slot, enum seat_action action, int x, int y)
{
    struct input_event events[6] = {EVENT(EV_ABS, ABS_MT_SLOT, slot)};
    int n = 1;
    if (action != SEAT_MOVE)
        events[n++] = (struct input_event)EVENT(EV_ABS, ABS_MT_TRACKING_ID,
                                                 action == SEAT_UP ? -1 : slot);
    if (action != SEAT_UP) {
        events[n++] = (struct input_event)EVENT(EV_ABS, ABS_MT_POSITION_X, x);
        events[n++] = (struct input_event)EVENT(EV_ABS, ABS_MT_POSITION_Y, y);
        events[n++] = (struct input_event)EVENT(EV_ABS, ABS_MT_PRESSURE, 50);
    }
    events[n++] = (struct input_event)EVENT(EV_SYN, SYN_REPORT, 0);
    return send_events(s->touch_fd, events, n);
}

static bool route_contact(struct seat *s, int slot, enum seat_action action)
{
    struct seat_point points[10];
    int count = 0, index = 0;
    for (int i = 0; i < 10; ++i) {
        if (!s->slots[i].active && i != slot)
            continue;
        if (i == slot)
            index = count;
        points[count++] = (struct seat_point){i, s->slots[i].x, s->slots[i].y};
    }
    return s->gesture->touch(s->gesture->data, action, index, points, count);
}

bool seat_map(const struct seat_target *target, int *x, int *y)
{
    int width = target->surface.width, height = target->surface.height;
    if (*x < 0 || *y < 0 || *x >= width * 256LL || *y >= height * 256LL)
        return false;
    *x = (int64_t)*x * target->pixels.width / (width * 256LL);
    *y = (int64_t)*y * target->pixels.height / (height * 256LL);
    return scene_point(target->display, target->pixels, x, y);
}

bool seat_left_surface(const struct seat *s)
{
    const struct seat_target *t = s->pointer_focus;
    return t && s->buttons == 1 && (s->x < 0 || s->y < 0 || s->x >= t->surface.width * 256 ||
                                    s->y >= t->surface.height * 256);
}

// Android accepts one injected gesture at a time, over all windows.
static struct seat *touching;

static void contact(struct seat *s, struct seat_target *target, int64_t id,
                    enum seat_action action, int x, int y)
{
    // One Android touchscreen can have only one gesture in progress.
    if (!target || (s->gesture && s->gesture != target) || (target->touch && s->buttons))
        return;
    int slot = -1;
    for (int i = 0; i < 10; ++i) {
        if (s->slots[i].active && s->slots[i].id == id) {
            if (action == SEAT_DOWN)
                return;
            slot = i;
            break;
        }
        if (action == SEAT_DOWN && slot < 0 && !s->slots[i].active)
            slot = i;
    }
    if (slot < 0)
        return;
    if (action != SEAT_UP) {
        if (!seat_map(target, &x, &y))
            return;
        s->slots[slot].x = x;
        s->slots[slot].y = y;
    }
    s->gesture = target;
    if (target->touch)
        touching = s;
    bool sent = target->touch ? route_contact(s, slot, action)
                              : fifo_contact(s, slot, action, x, y);
    if (sent || action == SEAT_UP) {
        s->slots[slot].active = action != SEAT_UP;
        s->slots[slot].id = id;
    }
    for (int i = 0; i < 10; ++i)
        if (s->slots[i].active)
            return;
    s->gesture = NULL;
}

static struct seat_target *target_of(struct wl_surface *surface)
{
    return surface ? wl_surface_get_user_data(surface) : NULL;
}

void seat_wake(struct seat *s)
{
    // Unlike the power key this never puts Android to sleep.
    struct input_event events[] = {EVENT(EV_KEY, KEY_WAKEUP, 1), EVENT(EV_SYN, SYN_REPORT, 0),
                                   EVENT(EV_KEY, KEY_WAKEUP, 0), EVENT(EV_SYN, SYN_REPORT, 0)};
    send_events(s->key_fd, events, 4);
}

// Android may have dozed off by itself while the user was only looking.
static void wake_if_idle(struct seat *s)
{
    struct timespec now;
    clock_gettime(CLOCK_BOOTTIME, &now);
    if (now.tv_sec - s->used > 10)
        seat_wake(s);
    s->used = now.tv_sec;
}

static void down(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time,
                 struct wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    struct seat *s = data;
    s->serial = serial;
    wake_if_idle(s);
    struct seat_target *target = target_of(surface);
    // Lomiri can take over a swipe without ending the touch. Android would
    // refuse every new touch until the old one ends.
    if (target && target->touch && touching && touching != s)
        seat_cancel_touch(touching);
    for (int i = 0; i < 10; ++i)
        if (s->slots[i].active && s->slots[i].id == id)
            seat_cancel_touch(s);
    contact(s, target, id, SEAT_DOWN, x, y);
}

static void motion(void *data, struct wl_touch *touch, uint32_t time, int32_t id,
                   wl_fixed_t x, wl_fixed_t y)
{
    struct seat *s = data;
    contact(s, s->gesture, id, SEAT_MOVE, x, y);
}

static void up(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time, int32_t id)
{
    struct seat *s = data;
    contact(s, s->gesture, id, SEAT_UP, 0, 0);
}

static void frame(void *data, struct wl_touch *touch) {}

void seat_cancel_touch(struct seat *s)
{
    if (s->gesture && s->gesture->touch) {
        route_contact(s, -1, SEAT_CANCEL);
        for (int i = 0; i < 10; ++i)
            s->slots[i].active = false;
        s->gesture = NULL;
        return;
    }
    for (int i = 0; i < 10; ++i)
        if (s->slots[i].active)
            contact(s, s->gesture, s->slots[i].id, SEAT_UP, 0, 0);
}

static void cancel(void *data, struct wl_touch *touch)
{
    seat_cancel_touch(data);
}

static uint32_t meta_state(const struct seat *s)
{
    // Each side sets its own bit and the common one.
    static const struct { uint16_t key; uint32_t meta; } keys[] = {
        {KEY_LEFTSHIFT, 0x41}, {KEY_RIGHTSHIFT, 0x81}, {KEY_LEFTALT, 0x12}, {KEY_RIGHTALT, 0x22},
        {KEY_LEFTCTRL, 0x3000}, {KEY_RIGHTCTRL, 0x5000}, {KEY_LEFTMETA, 0x30000},
        {KEY_RIGHTMETA, 0x50000}};
    uint32_t meta = 0;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        if (s->keys[keys[i].key])
            meta |= keys[i].meta;
    return meta;
}

static bool mouse(struct seat *s, struct mouse_event event)
{
    struct seat_target *target = s->pointer_focus;
    if (!target || !target->mouse || target->surface.width <= 0 || target->surface.height <= 0)
        return false;
    // Injected touch and mouse share a device. Only one can be down.
    if (s->gesture && s->gesture->touch)
        return false;
    // A drag can leave the surface.
    int right = target->surface.width * 256 - 1, bottom = target->surface.height * 256 - 1;
    event.x = s->x < 0 ? 0 : s->x > right ? right : s->x;
    event.y = s->y < 0 ? 0 : s->y > bottom ? bottom : s->y;
    if (seat_map(target, &event.x, &event.y)) {
        s->mouse_x = event.x;
        s->mouse_y = event.y;
    } else {
        // Outside the picture. A held button still has to be released.
        if (event.action != MOUSE_DRAG && event.action != MOUSE_RELEASE &&
            event.action != MOUSE_CANCEL && event.action != MOUSE_EXIT)
            return false;
        event.x = s->mouse_x;
        event.y = s->mouse_y;
    }
    event.buttons = s->buttons;
    event.meta = meta_state(s);
    return target->mouse(target->data, &event);
}

// The full UI has a mouse device of its own.
static bool full_ui(const struct seat *s)
{
    return s->pointer_focus && !s->pointer_focus->mouse && s->pointer_fd >= 0;
}

static void move(void *data, struct wl_pointer *pointer, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    struct seat *s = data;
    s->x = x;
    s->y = y;
    if (!full_ui(s)) {
        mouse(s, (struct mouse_event){.action = s->buttons ? MOUSE_DRAG : MOUSE_HOVER});
        return;
    }
    if (!seat_map(s->pointer_focus, &x, &y))
        return;
    // Only the absolute position matters, but a mouse has to report movement.
    struct input_event events[] = {EVENT(EV_ABS, ABS_X, x), EVENT(EV_ABS, ABS_Y, y),
                                   EVENT(EV_REL, REL_X, 1), EVENT(EV_REL, REL_Y, 1),
                                   EVENT(EV_SYN, SYN_REPORT, 0)};
    send_events(s->pointer_fd, events, 5);
}

static void enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                  struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y)
{
    struct seat *s = data;
    s->serial = serial;
    s->pointer_focus = target_of(surface);
    s->buttons = 0;
    s->wheel[0] = s->wheel[1] = 0;
    if (s->pointer_focus && !s->pointer_focus->mouse && s->pointer_fd < 0)
        s->pointer_fd = acquire_pipe(&pointer_pipe);
    move(data, pointer, 0, x, y);
}

static const struct { uint16_t code; uint32_t button; } mouse_buttons[] = {
    {BTN_LEFT, 1}, {BTN_RIGHT, 2}, {BTN_MIDDLE, 4}, {BTN_SIDE, 8}, {BTN_BACK, 8},
    {BTN_EXTRA, 16}, {BTN_FORWARD, 16}};

static void leave(void *data, struct wl_pointer *pointer, uint32_t serial, struct wl_surface *surface)
{
    struct seat *s = data;
    if (full_ui(s)) {
        for (size_t i = 0; i < sizeof(mouse_buttons) / sizeof(mouse_buttons[0]); ++i) {
            struct input_event events[] = {EVENT(EV_KEY, mouse_buttons[i].code, 0),
                                           EVENT(EV_SYN, SYN_REPORT, 0)};
            if (s->buttons & mouse_buttons[i].button)
                send_events(s->pointer_fd, events, 2);
        }
    } else {
        enum mouse_action action = s->buttons ? MOUSE_CANCEL : MOUSE_EXIT;
        s->buttons = 0;
        mouse(s, (struct mouse_event){.action = action});
    }
    s->buttons = 0;
    s->pointer_focus = NULL;
}

static void button(void *data, struct wl_pointer *pointer, uint32_t serial, uint32_t time,
                   uint32_t code, uint32_t state)
{
    struct seat *s = data;
    uint32_t bit = 0;
    s->serial = serial;
    if (state) {
        s->press_serial = serial;
        wake_if_idle(s);
    }
    for (size_t i = 0; i < sizeof(mouse_buttons) / sizeof(mouse_buttons[0]); ++i)
        if (mouse_buttons[i].code == code)
            bit = mouse_buttons[i].button;
    if (!bit || !s->pointer_focus || !(s->buttons & bit) == !state)
        return;
    struct input_event events[] = {EVENT(EV_KEY, code, state), EVENT(EV_SYN, SYN_REPORT, 0)};
    if (full_ui(s)) {
        if (send_events(s->pointer_fd, events, 2))
            s->buttons ^= bit;
        return;
    }
    s->buttons ^= bit;
    bool sent = mouse(s, (struct mouse_event){.action = state ? MOUSE_PRESS : MOUSE_RELEASE,
                                              .button = bit});
    if (state && !sent)
        s->buttons ^= bit;
}

static void axis(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis, wl_fixed_t v)
{
    struct seat *s = data;
    if (!v || !s->pointer_focus || axis > WL_POINTER_AXIS_HORIZONTAL_SCROLL)
        return;
    // Wayland v1 uses ten surface units per wheel detent. Keep touchpad fractions.
    bool vertical = axis == WL_POINTER_AXIS_VERTICAL_SCROLL;
    float delta = wl_fixed_to_double(v) / (vertical ? -10.0 : 10.0);
    if (!full_ui(s)) {
        mouse(s, (struct mouse_event){.action = MOUSE_SCROLL, .horizontal = vertical ? 0 : delta,
                                      .vertical = vertical ? delta : 0});
        return;
    }
    // The evdev wheel has whole detents only.
    s->wheel[axis] += delta;
    int detents = s->wheel[axis];
    if (!detents)
        return;
    s->wheel[axis] -= detents;
    struct input_event events[] = {EVENT(EV_REL, vertical ? REL_WHEEL : REL_HWHEEL, detents),
                                   EVENT(EV_SYN, SYN_REPORT, 0)};
    send_events(s->pointer_fd, events, 2);
}

static void keymap(void *data, struct wl_keyboard *keyboard, uint32_t format, int fd, uint32_t size)
{
    close(fd);
}

static void focus(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                  struct wl_surface *surface, struct wl_array *keys)
{
    struct seat *s = data;
    s->serial = serial;
    s->keyboard_focus = target_of(surface);
    // Unlocking the host may bring no activation, only this.
    seat_wake(s);
}

// The host switches between app windows. Android would switch its tasks too.
static bool host_shortcut(struct seat *s, uint32_t code, uint32_t state)
{
    if (code == KEY_LEFTMETA || code == KEY_RIGHTMETA) {
        s->super[code == KEY_RIGHTMETA] = state;
        return true;
    }
    return state && (s->super[0] || s->super[1] ||
            (code == KEY_TAB && (s->keys[KEY_LEFTALT] || s->keys[KEY_RIGHTALT])));
}

static void key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time,
                uint32_t code, uint32_t state)
{
    struct seat *s = data;
    struct seat_target *target = s->keyboard_focus;
    if (serial) s->serial = serial;
    if (!target || code >= sizeof(s->keys) / sizeof(s->keys[0]))
        return;
    // Locking the host would put Android to sleep, and nothing wakes it again.
    if (code == KEY_POWER)
        return;
    if ((target->key_target && host_shortcut(s, code, state)) || s->keys[code] == !!state)
        return;
    if (state && target->key_target && !target->key_target(target->data, true))
        return;
    struct input_event events[] = {EVENT(EV_KEY, code, state), EVENT(EV_SYN, SYN_REPORT, 0)};
    if (send_events(s->key_fd, events, 2))
        s->keys[code] = state;
}

static void blur(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface)
{
    struct seat *s = data;
    s->super[0] = s->super[1] = false;
    for (unsigned i = 0; i < sizeof(s->keys) / sizeof(s->keys[0]); ++i)
        if (s->keys[i])
            key(data, keyboard, 0, 0, i, 0);
    struct seat_target *target = s->keyboard_focus;
    if (target && target->key_target)
        target->key_target(target->data, false);
    s->keyboard_focus = NULL;
}

void seat_forget(struct seat *s, struct seat_target *target)
{
    if (s->gesture == target)
        cancel(s, s->touch);
    if (s->pointer_focus == target)
        leave(s, s->pointer, 0, NULL);
    if (s->keyboard_focus == target)
        blur(s, s->keyboard, 0, NULL);
}

static void modifiers(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                      uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {}

static void capabilities(void *data, struct wl_seat *handle, uint32_t caps)
{
    struct seat *s = data;
    static const struct wl_touch_listener touches = {
        .down = down, .motion = motion, .up = up, .frame = frame, .cancel = cancel};
    static const struct wl_pointer_listener pointer = {
        .enter = enter, .leave = leave, .motion = move, .button = button, .axis = axis};
    static const struct wl_keyboard_listener keyboard = {
        .keymap = keymap, .enter = focus, .leave = blur, .key = key, .modifiers = modifiers};
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !s->touch) {
        s->touch = wl_seat_get_touch(handle);
        wl_touch_add_listener(s->touch, &touches, s);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && s->touch) {
        cancel(s, s->touch);
        wl_touch_destroy(s->touch);
        s->touch = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !s->pointer) {
        s->pointer = wl_seat_get_pointer(handle);
        wl_pointer_add_listener(s->pointer, &pointer, s);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && s->pointer) {
        leave(s, s->pointer, 0, NULL);
        wl_pointer_destroy(s->pointer);
        s->pointer = NULL;
        release_pipe(&pointer_pipe, s->pointer_fd);
        s->pointer_fd = -1;
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !s->keyboard) {
        s->key_fd = acquire_pipe(&key_pipe);
        s->keyboard = wl_seat_get_keyboard(handle);
        wl_keyboard_add_listener(s->keyboard, &keyboard, s);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && s->keyboard) {
        blur(s, s->keyboard, 0, NULL);
        wl_keyboard_destroy(s->keyboard);
        s->keyboard = NULL;
        release_pipe(&key_pipe, s->key_fd);
        s->key_fd = -1;
    }
}

void seat_bind(struct seat *s, struct wl_registry *registry, uint32_t name)
{
    static const struct wl_seat_listener listener = {.capabilities = capabilities};
    s->touch_fd = acquire_pipe(&touch_pipe);
    s->pointer_fd = -1;
    s->handle = wl_registry_bind(registry, name, &wl_seat_interface, 1);
    s->name = name;
    wl_seat_add_listener(s->handle, &listener, s);
}

void seat_close(struct seat *s)
{
    if (s->handle) {
        capabilities(s, s->handle, 0);
        if (touching == s)
            touching = NULL;
        release_pipe(&touch_pipe, s->touch_fd);
        s->touch_fd = -1;
        wl_seat_destroy(s->handle);
        s->handle = NULL;
        s->serial = 0;
    }
}
