#include <assert.h>
#include <string.h>
#include <wayland-client.h>
// Test surfaces are the targets themselves.
#define wl_surface_get_user_data(surface) ((void *)(surface))
#include "seat.c"

static void check_packet(int fd, int slot, int tracking, int x, int y)
{
    struct input_event packet[6];
    int count = tracking < 0 ? 3 : 6;
    assert(read(fd, packet, sizeof(packet)) == (ssize_t)(count * sizeof(packet[0])));
    assert(packet[0].code == ABS_MT_SLOT && packet[0].value == slot);
    assert(packet[1].code == ABS_MT_TRACKING_ID && packet[1].value == tracking);
    if (tracking >= 0) {
        assert(packet[2].code == ABS_MT_POSITION_X && packet[2].value == x);
        assert(packet[3].code == ABS_MT_POSITION_Y && packet[3].value == y);
    }
    assert(packet[count-1].type == EV_SYN);
}

static int contacts, key_target, mice;

static bool moused(void *data, const struct mouse_event *e)
{
    static const struct mouse_event expected[] = {
        {.action = MOUSE_HOVER},
        {.action = MOUSE_SCROLL, .vertical = -1},
        {.action = MOUSE_SCROLL, .horizontal = 0.25f},
        {.action = MOUSE_PRESS, .button = 2, .buttons = 2},
        {.action = MOUSE_PRESS, .button = 1, .buttons = 3, .meta = 0x3000},
        {.action = MOUSE_DRAG, .buttons = 3, .meta = 0x3000},
        {.action = MOUSE_RELEASE, .button = 2, .buttons = 1},
        {.action = MOUSE_RELEASE, .button = 1},
        {.action = MOUSE_EXIT},
        {.action = MOUSE_HOVER},
        {.action = MOUSE_PRESS, .button = 1, .buttons = 1},
        {.action = MOUSE_CANCEL},
    };
    assert(data == &contacts && mice < (int)(sizeof(expected) / sizeof(expected[0])));
    const struct mouse_event *want = &expected[mice++];
    assert(e->action == want->action && e->button == want->button && e->buttons == want->buttons);
    assert(e->meta == want->meta && e->horizontal == want->horizontal);
    assert(e->vertical == want->vertical);
    assert(e->x == 480 && e->y == 800);
    return true;
}

static void test_mouse(struct seat *s, struct seat_target *card, int fd)
{
    int x = wl_fixed_from_int(500), y = wl_fixed_from_int(400);
    s->pointer_focus = card;
    move(s, NULL, 0, x, y);
    axis(s, NULL, 0, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_int(10));
    axis(s, NULL, 0, WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_double(2.5));
    button(s, NULL, 0, 0, BTN_RIGHT, 1);
    button(s, NULL, 0, 0, BTN_RIGHT, 1);
    s->keys[KEY_LEFTCTRL] = true;
    button(s, NULL, 0, 0, BTN_LEFT, 1);
    move(s, NULL, 0, wl_fixed_from_int(5000), y);
    s->keys[KEY_LEFTCTRL] = false;
    contact(s, card, 3, SEAT_DOWN, x, y); // no touch during a drag
    assert(!s->gesture);
    button(s, NULL, 0, 0, BTN_RIGHT, 0);
    button(s, NULL, 0, 0, BTN_LEFT, 0);
    leave(s, NULL, 0, NULL);
    s->pointer_focus = card;
    move(s, NULL, 0, x, y);
    button(s, NULL, 0, 0, BTN_LEFT, 1);
    leave(s, NULL, 0, NULL);
    assert(mice == 12 && !s->buttons && !s->pointer_focus);

    // The full UI writes a mouse device.
    struct seat_target full = {.display = {960,2080}, .surface = {1000,1040}, .pixels = {1500,1560}};
    struct input_event e[8];
    s->pointer_focus = &full;
    move(s, NULL, 0, x, y);
    assert(read(fd, e, sizeof(e)) == (ssize_t)(5 * sizeof(e[0])));
    assert(e[0].code == ABS_X && e[0].value == 480 && e[1].code == ABS_Y && e[1].value == 800);
    axis(s, NULL, 0, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_int(5));
    assert(read(fd, e, sizeof(e)) < 0);
    axis(s, NULL, 0, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_int(5));
    assert(read(fd, e, sizeof(e)) == (ssize_t)(2 * sizeof(e[0])));
    assert(e[0].type == EV_REL && e[0].code == REL_WHEEL && e[0].value == -1);
    button(s, NULL, 0, 0, BTN_RIGHT, 1);
    leave(s, NULL, 0, NULL);
    assert(read(fd, e, sizeof(e)) == (ssize_t)(4 * sizeof(e[0])));
    assert(e[0].code == BTN_RIGHT && e[0].value == 1 && e[2].code == BTN_RIGHT && !e[2].value);
}

static bool routed(void *data, enum seat_action action, int index,
                   const struct seat_point *points, int count)
{
    assert(data == &contacts);
    assert(points[0].id == 0 && points[0].x == 480);
    assert(points[0].y == (contacts < 2 ? 800 : 801));
    switch (contacts++) {
    case 0:
        assert(action == SEAT_DOWN && index == 0 && count == 1);
        break;
    case 1:
        assert(action == SEAT_DOWN && index == 1 && count == 2);
        assert(points[1].id == 1 && points[1].x == 0);
        break;
    case 2:
        assert(action == SEAT_MOVE && index == 0 && count == 2);
        break;
    case 3:
        assert(action == SEAT_UP && index == 1 && count == 2);
        break;
    case 4:
        assert(action == SEAT_CANCEL && count == 1);
        break;
    default:
        assert(false);
    }
    return true;
}

static bool target_key(void *data, bool focused)
{
    assert(data == &contacts);
    key_target = focused;
    return true;
}

static char calls[16];

static bool record(void *data, enum seat_action action, int index,
                   const struct seat_point *points, int count)
{
    char call[] = {*(char *)data, "dmuc"[action], 0};
    strcat(calls, call);
    return true;
}

static void test_lost_up(void)
{
    struct extent size = {100, 100};
    struct seat_target a = {size, size, size, .data = "A", .touch = record};
    struct seat_target b = {size, size, size, .data = "B", .touch = record};
    struct seat first = {.used = INT64_MAX}, second = {.used = INT64_MAX};
    struct wl_surface *on_a = (struct wl_surface *)&a, *on_b = (struct wl_surface *)&b;
    // The host never ends the touch on A.
    down(&first, NULL, 0, 0, on_a, 0, 0, 0);
    down(&second, NULL, 0, 0, on_b, 0, 0, 0);
    up(&second, NULL, 0, 0, 0);
    assert(!strcmp(calls, "AdAcBdBu") && !first.gesture && !second.gesture);
    calls[0] = 0;
    // The same window can be the next one touched.
    down(&first, NULL, 0, 0, on_a, 0, 0, 0);
    down(&first, NULL, 0, 0, on_a, 0, 0, 0);
    up(&first, NULL, 0, 0, 0);
    assert(!strcmp(calls, "AdAcAdAu") && !first.gesture);
    calls[0] = 0;
    // A second finger is not a lost touch.
    down(&first, NULL, 0, 0, on_a, 0, 0, 0);
    down(&first, NULL, 0, 0, on_a, 1, 0, 0);
    seat_cancel_touch(&first);
    up(&first, NULL, 0, 0, 0);
    assert(!strcmp(calls, "AdAdAc") && !first.gesture);
}

int main(void)
{
    int fds[2];
    assert(pipe(fds) == 0);
    assert(fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0);
    struct seat_target full = {.display = {960,2080}, .surface = {1000,1040}, .pixels = {1500,1560}};
    struct seat_target card = full;
    struct seat s = {.used = INT64_MAX, .touch_fd = fds[1], .key_fd = fds[1], .pointer_fd = fds[1]};
    contact(&s, &full, 99, SEAT_DOWN, 0, 0);
    contact(&s, &full, 42, SEAT_DOWN, wl_fixed_from_int(500), wl_fixed_from_int(400));
    check_packet(fds[0], 0, 0, 480, 800);
    contact(&s, &full, -7, SEAT_DOWN, wl_fixed_from_int(260), 0);
    check_packet(fds[0], 1, 1, 0, 0);
    up(&s, NULL, 0, 0, 42);
    check_packet(fds[0], 0, -1, 0, 0);
    cancel(&s, NULL);
    check_packet(fds[0], 1, -1, 0, 0);
    full.display = full.pixels = (struct extent){961,2079};
    full.surface = (struct extent){366,792};
    contact(&s, &full, 1, SEAT_DOWN, wl_fixed_from_double(365.99), wl_fixed_from_double(791.99));
    check_packet(fds[0], 0, 0, 960, 2078);
    cancel(&s, NULL);
    check_packet(fds[0], 0, -1, 0, 0);
    card.data = &contacts;
    card.touch = routed;
    card.key_target = target_key;
    card.mouse = moused;
    test_mouse(&s, &card, fds[0]);
    s.keyboard_focus = &card;
    contact(&s, &card, 1, SEAT_DOWN, wl_fixed_from_int(500), wl_fixed_from_int(400));
    contact(&s, &full, 4, SEAT_DOWN, wl_fixed_from_int(250), 0);
    contact(&s, &card, 9, SEAT_DOWN, wl_fixed_from_int(260), 0);
    contact(&s, &card, 1, SEAT_MOVE, wl_fixed_from_int(500), wl_fixed_from_int(401));
    up(&s, NULL, 0, 0, 9);
    key(&s, NULL, 0, 0, KEY_A, 1);
    assert(key_target);
    // Super and Alt+Tab stay with the host.
    key(&s, NULL, 0, 0, KEY_LEFTMETA, 1);
    key(&s, NULL, 0, 0, KEY_DOWN, 1);
    key(&s, NULL, 0, 0, KEY_LEFTMETA, 0);
    assert(!s.super[0] && !s.keys[KEY_LEFTMETA] && !s.keys[KEY_DOWN]);
    key(&s, NULL, 0, 0, KEY_POWER, 1);
    assert(!s.keys[KEY_POWER]);
    s.keys[KEY_LEFTALT] = true;
    key(&s, NULL, 0, 0, KEY_TAB, 1);
    assert(!s.keys[KEY_TAB]);
    s.keys[KEY_LEFTALT] = false;
    seat_forget(&s, &full);
    assert(s.gesture == &card);
    seat_forget(&s, &card);
    assert(contacts == 5 && !s.gesture && !s.keyboard_focus && !s.pointer_focus && !key_target);
    struct input_event packet[4];
    assert(read(fds[0], packet, sizeof(packet)) == sizeof(packet));
    assert(packet[0].code == KEY_A && packet[0].value == 1);
    assert(packet[2].code == KEY_A && packet[2].value == 0);
    close(fds[0]);
    close(fds[1]);
    test_lost_up();
    puts("seat tests passed");
}
