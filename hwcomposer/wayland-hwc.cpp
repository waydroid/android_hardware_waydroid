/*
 * Copyright © 2011 Benjamin Franzke
 * Copyright © 2010 Intel Corporation
 * Copyright © 2014 Collabora Ltd.
 * Copyright © 2021 Waydroid Project.
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT.  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "wayland-hwc.h"

#include "hwcomposer.h"
#include "egl-tools.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <assert.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <signal.h>
#include <time.h>
#include <fcntl.h>
#include <getopt.h>
#include <errno.h>
#include <linux/input.h>
#include <linux/memfd.h>
#include <drm_fourcc.h>
#include <system/graphics.h>
#include <syscall.h>
#include <cmath>
#include <algorithm>

#include <libsync/sw_sync.h>
#include <sync/sync.h>
#include <hardware/gralloc.h>
#include <log/log.h>
#include <sys/resource.h>

#define ATRACE_TAG ATRACE_TAG_GRAPHICS
#include <cutils/trace.h>
#include <cutils/properties.h>
#include <utils/Timers.h>
#include <sys/system_properties.h>

#include <xkbcommon/xkbcommon.h>
#include <cinttypes>

#include "gralloc_handler.h"

#include <wayland-client.h>
#include <wayland-android-client-protocol.h>
#include "linux-dmabuf-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "tablet-unstable-v2-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "pointer-gestures-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"

using ::android::hardware::hidl_string;

struct buffer;

buffer::~buffer() {
    if (wl_buffer) {
        if (conn && !conn->proxies_valid)
            ALOGE("buffer %p outlived its connection; wl_display_disconnect already freed its wl_buffer", this);
        else
            wl_buffer_destroy(wl_buffer);
    }
    if (isShm && shm_data && shm_data != MAP_FAILED)
        munmap(shm_data, size);
}

/* The size in Android pixels of the area behind a card window of width x
 * height (logical), or 0x0 when it fills the display. A window the display's
 * size, either way round, fills it: the phone's fullscreen cards and their
 * rotation. */
static std::pair<int32_t, int32_t>
card_area_size(const struct display *display, int32_t width, int32_t height)
{
    const int32_t dw = display->width, dh = display->height;
    if (width <= 1 || height <= 1 || dw <= 0 || dh <= 0
            || (width == dw && height == dh) || (width == dh && height == dw))
        return {0, 0};
    /* floor, as hwc_attribute sizes the Android display. */
    const double s = display->scale;
    return {static_cast<int32_t>(std::floor(std::min(width, dw) * s)),
            static_cast<int32_t>(std::floor(std::min(height, dh) * s))};
}

/* Where a card's content goes: its area starts at the display's origin, so
 * of a display-sized frame only that corner holds it. Sets the viewport's
 * source to the corner and stretches it over the window. qtmir ignores the
 * source, so SurfaceFlinger captures just the area. Returns the destination. */
std::pair<int32_t, int32_t>
set_card_viewport(const struct window *window, struct wp_viewport *viewport,
                  int32_t buffer_width, int32_t buffer_height)
{
    const struct display *display = window->conn->dpy;
    const int32_t ww = window->configured_width, wh = window->configured_height;
    auto [aw, ah] = window->conn->is_ctl ? std::pair<int32_t, int32_t>{0, 0}
                                         : card_area_size(display, ww, wh);
    if (!aw) {
        wp_viewport_set_source(viewport, wl_fixed_from_int(-1), wl_fixed_from_int(-1),
                               wl_fixed_from_int(-1), wl_fixed_from_int(-1));
        /* Android keeps sending frames of the old orientation until its
         * display rotates too: show them at their own shape, not squeezed.
         * Cropping would be nicer, but qtmir ignores the source. */
        int32_t dw = display->width, dh = display->height;
        if (buffer_width > 1 && buffer_height > 1
                && (buffer_width > buffer_height) != (dw > dh))
            std::swap(dw, dh);
        wp_viewport_set_destination(viewport, dw, dh);
        return {dw, dh};
    }
    /* A source outside the buffer is a fatal protocol error. */
    if (buffer_width > 0 && buffer_height > 0)
        wp_viewport_set_source(viewport, wl_fixed_from_int(0), wl_fixed_from_int(0),
                               wl_fixed_from_int(std::min(aw, buffer_width)),
                               wl_fixed_from_int(std::min(ah, buffer_height)));
    wp_viewport_set_destination(viewport, ww, wh);
    return {ww, wh};
}

/* Lay the card's apps out at its window's size. Debounced, see area_worker. */
static void
request_card_area(struct display *display, struct window *window)
{
    if (window->conn->is_ctl || display->task_input == nullptr
            || window->taskID == "none" || window->taskID == "0")
        return;
    std::scoped_lock lock(display->area_mutex);
    display->area_wanted[std::stoul(window->taskID)] = {window->configured_width,
                                                        window->configured_height};
    display->area_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    display->area_cond.notify_one();
}

/* Sends each card's latest wanted size once configures stop arriving. The
 * area size is worked out here, against the display size of the moment. */
static void
area_worker(struct display *display)
{
    std::map<uint32_t, std::pair<int32_t, int32_t>> sent;
    std::unique_lock<std::mutex> lock(display->area_mutex);
    while (!display->area_quit) {
        if (display->area_wanted.empty()) {
            display->area_cond.wait(lock);
            continue;
        }
        display->area_cond.wait_until(lock, display->area_deadline);
        if (display->area_quit)
            break;
        if (std::chrono::steady_clock::now() < display->area_deadline)
            continue;
        auto wanted = std::move(display->area_wanted);
        display->area_wanted.clear();
        lock.unlock();
        for (const auto &[card, size] : wanted) {
            const auto area = card_area_size(display, size.first, size.second);
            auto it = sent.find(card);
            if (it != sent.end() && it->second == area)
                continue;
            auto ret = display->task_input->setTaskSize(card, area.first, area.second);
            if (!ret.isOk()) {
                ALOGW("setTaskSize(%u): %s", card, ret.description().c_str());
            } else if (ret) {
                sent[card] = area;
                ALOGI("card %u: area %dx%d for window %dx%d", card, area.first, area.second,
                      size.first, size.second);
            } else {
                sent.erase(card);
            }
        }
        lock.lock();
    }
}

/* Attach a task-stream buffer that was stashed while the window could not
 * take it (initial configure not acked yet, or card deactivated). Runs on the
 * wayland thread. */
static void
attach_pending_stream_buffer(struct window *window)
{
    struct display *display = window->conn->dpy;
    std::shared_ptr<buffer> pending;
    {
        std::scoped_lock lock(display->windowsMutex);
        pending = std::move(window->pending_stream_buffer);
        window->pending_stream_buffer = nullptr;
    }
    if (pending && !window->layers.empty()) {
        auto &layer = window->layers[0];
        layer.attach_buffer(pending);
        layer.damage_surface(0, 0, INT32_MAX, INT32_MAX);
        if (layer.viewport)
            set_card_viewport(window, layer.viewport, pending->metadata.width,
                              pending->metadata.height);
        wl_surface_commit(layer.surface);
        wl_display_flush(window->conn->display);
    }
}

static void
xdg_surface_handle_configure(void *data, struct xdg_surface *surface,
                 uint32_t serial)
{
    auto window = static_cast<struct window *>(data);

    xdg_surface_ack_configure(surface, serial);
    /* The present loop does not commit task cards, and a new window
     * geometry only applies with a commit of this surface. The first one
     * too: the root starts at the display's size, and qtmir scales a window
     * whose root differs from its size. */
    if (!window->conn->is_ctl) {
        if (window->dedicated_background_surface && window->viewport
                && window->configured_width > 0)
            wp_viewport_set_destination(window->viewport, window->configured_width,
                                        window->configured_height);
        wl_surface_commit(window->surface);
    }

    window->configured = true;

    /* First task-stream buffer posted before this configure: attach it now
     * (post_task_buffer must not wait for the configure, see there). */
    attach_pending_stream_buffer(window);
}

static const struct xdg_surface_listener xdg_surface_listener = {
    xdg_surface_handle_configure,
};

void choose_width_height(struct display* display, int32_t hint_width, int32_t hint_height) {
    char property[PROPERTY_VALUE_MAX];
    int width = hint_width;
    int height = hint_height;

    // Ignore hint it requested
    if (property_get("persist.waydroid.width", property, nullptr) > 0) {
        display->isMaximized = false;
        width = atoi(property);
    }

    if (property_get("persist.waydroid.height", property, nullptr) > 0) {
        display->isMaximized = false;
        height = atoi(property);
    }

    display->width = width;
    display->height = height;
}

void
finished_calibrating(struct display *d)
{
    char property[PROPERTY_VALUE_MAX];
    int default_density = 180;
    std::string display_scale = std::to_string(d->scale);
    property_set("waydroid.display_scale", display_scale.c_str());
    if (property_get("ro.sf.lcd_density", property, nullptr) <= 0) {
        std::string lcd_density = std::to_string(int(default_density * d->scale));
        property_set("ro.sf.lcd_density", lcd_density.c_str());
    }

    choose_width_height(d, d->req_width, d->req_height);
}

/* A uinput FIFO is one Android input device for the whole HAL, not a property
 * of the connection whose seat happened to announce the capability: EventHub
 * registers a device for every node that exists, and a second connection must
 * neither disturb the fd another one is writing to nor unlink the node.
 * mkfifo on an existing path is a harmless EEXIST. */
void
ensure_input_pipe(int input_type)
{
    mkfifo(INPUT_PIPE_NAME[input_type], S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
    chown(INPUT_PIPE_NAME[input_type], 1000, 1000);
}

/* Recreate the node so InputFlinger reopens it -- that is how a display
 * geometry change reaches the touchscreen. Runs on the resize worker while
 * connection threads write events, so it takes the lock ensure_pipe uses. */
void
reset_input_pipe(struct display *display, int input_type)
{
    std::scoped_lock lock(display->input_mutex);
    display->input_fd[input_type] = -1;
    remove(INPUT_PIPE_NAME[input_type]);
    ensure_input_pipe(input_type);
}

void
init_input_devices(struct display *display)
{
    /* display is value-initialised, so the fds start at 0 -- a valid
     * descriptor as far as ensure_pipe is concerned, which would send every
     * event to stdin. */
    for (int i = 0; i < INPUT_TOTAL; i++)
        display->input_fd[i] = -1;

    display->reverseScroll = property_get_bool("persist.waydroid.reverse_scrolling", false);
    display->scrollSensitivity = property_get_int32("persist.waydroid.scroll_sensitivity", 25);
    display->zoomSensitivity = property_get_int32("persist.waydroid.zoom_sensitivity", 96);
}

/* Grace before a settled host window size is pushed to Android. Every
 * intermediate size of a drag would otherwise hotplug the display; see
 * display::resize_mutex. 0 pushes it as soon as the worker can run. */
static constexpr int32_t kResizeSettleDefaultMs = 250;

/* A rotation turns the display in one configure, so it skips the grace: a
 * drag almost never flips portrait and landscape. */
static void
arm_resize_settle(struct display *display, bool turned = false)
{
    auto settle = std::chrono::milliseconds(turned ? 0 : std::max(0, property_get_int32(
        "persist.waydroid.resize_settle_ms", kResizeSettleDefaultMs)));
    std::scoped_lock lock(display->resize_mutex);
    /* The size the caller just wrote. The worker hotplugs only if it still
     * stands, so it can never publish a width from one configure and a height
     * from the next. */
    display->resize_width = display->width;
    display->resize_height = display->height;
    display->resize_deadline = std::chrono::steady_clock::now() + settle;
    display->resize_armed = true;
    display->resize_cond.notify_one();
}

/* invalidate takes the adapter's state mutex, and hwc_set runs with that mutex
 * held while it waits for windowsMutex -- so invalidating under windowsMutex
 * deadlocks the two. Defer to the vsync thread instead of hanging the display. */
void
request_frame(struct display *display)
{
    if (display->windowsMutex.held_by_caller()) {
        ALOGE("request_frame with windowsMutex held; deferring to the vsync thread");
        display->want_frame.store(true);
        return;
    }
    if (display->procs && display->procs->invalidate)
        display->procs->invalidate(display->procs);
}

void
do_hotplug(struct display *display) {
    if (display->ctl->touch) {
        char property[PROPERTY_VALUE_MAX];
        int width = floor(display->width * display->scale);
        int height = floor(display->height * display->scale);

        if (property_get("persist.waydroid.width_padding", property, nullptr) > 0)
            width -= atoi(property);
        std::string width_str = std::to_string(width);
        property_set("waydroid.display_width", width_str.c_str());

        if (property_get("persist.waydroid.height_padding", property, nullptr) > 0)
            height -= atoi(property);
        std::string height_str = std::to_string(height);
        property_set("waydroid.display_height", height_str.c_str());

        reset_input_pipe(display, INPUT_TOUCH);
    }
    display->needHotplug = true;
    request_frame(display);
}

/* Grace before concluding "no Waydroid toplevel is engaged" and dozing.
 * Deliberately lazy: brief focus loss (a drawer peek, an A->B switch, reading
 * a notification) must not pause apps. Closing all cards and host visibility
 * loss doze after the shorter kHiddenDozeGrace instead; this timer is only
 * insurance for host states that emit no visibility signal. Tunable via
 * persist.waydroid.unfocused_doze_ms; 0 disables the unfocused doze. */
static constexpr int32_t kUnfocusedDozeDefaultMs = 10000;

static std::chrono::milliseconds
unfocused_doze_grace()
{
    return std::chrono::milliseconds(property_get_int32(
        "persist.waydroid.unfocused_doze_ms", kUnfocusedDozeDefaultMs));
}

/* Repeat asserts from a stream of touches are pointless; one per gesture is
 * plenty and setFocusedTask is a binder round trip. */
static constexpr auto kFocusAssertDebounce = std::chrono::milliseconds(500);

/* Where a layer surface sits in the Android display, for translating
 * surface-local input. Only the layer-driven modes record offsets; a task
 * stream is a full-display canvas on its own toplevel, so {0,0} is its real
 * offset and not a fallback. Never insert: this runs on the wayland thread
 * while the compose thread writes the map. */
static struct layerFrame
layer_offset(struct wl_conn *conn, struct wl_surface *surface)
{
    auto it = conn->layers.find(surface);
    return it == conn->layers.end() ? layerFrame{0, 0} : it->second;
}

/* Input lands on whichever surface the compositor picked: a toplevel or one of
 * its layer subsurfaces. Both carry their window as user data, but a freed
 * proxy's memory can be handed back out by another connection's next
 * wl_compositor_create_surface, so confirm the window belongs to this
 * connection before trusting it. Caller must hold windowsMutex. */
static struct window *
window_for_surface(struct wl_conn *conn, struct wl_surface *surface)
{
    if (!surface)
        return nullptr;

    auto *w = reinterpret_cast<struct window *>(wl_surface_get_user_data(surface));
    if (w && w->conn == conn)
        return w;

    for (auto const &[key, window] : conn->dpy->windows) {
        (void)key;
        if (window->conn != conn)
            continue;
        if (window->surface == surface)
            return window.get();
        for (auto const &layer : window->layers) {
            if (layer.surface == surface)
                return window.get();
        }
    }
    return nullptr;
}

/* Android can background a task by itself -- back on the root activity, an
 * in-app exit -- while the host keeps showing and focusing its card. Focus
 * edges say nothing then: the host focus never changed, so no ACTIVATED edge
 * arrives and the card stays frozen with no way back. Reconcile on real
 * engagement instead, comparing against the focus the @1.3 control plane
 * reports and acting only when the two disagree. Engagement is the guard that
 * keeps this from fighting an intentional back press, which arrives with no
 * host input at all. */
static void
reassert_task_focus(struct wl_conn *conn, struct wl_surface *surface, const char *reason)
{
    struct display *display = conn->dpy;
    if (display->task == nullptr || !surface)
        return;

    /* Only from this connection's wayland thread. window::create pumps
     * configure events from hwc_set with windowsMutex held, and a binder call
     * under that lock deadlocks against the adapter mutex. */
    if (!pthread_equal(pthread_self(), conn->wayland_thread))
        return;

    int task_id;
    std::string appID;
    {
        /* Resolve and read under one lock: hwc_set destroys windows on another
         * thread, so a window pointer must not outlive the lock. */
        std::scoped_lock lock(display->windowsMutex);
        struct window *window = window_for_surface(conn, surface);
        if (!window)
            return;

        const std::string &tid = window->taskID;
        if (tid == "none" || tid == "0")
            return;

        auto it = display->tasks.find(tid);
        if (it != display->tasks.end()) {
            if (display->card_focused(tid) || it->second.closing)
                return;
        } else if (display->task_events_seen) {
            // The control plane is live and knows no such task: nothing to raise.
            return;
        }

        auto now = std::chrono::steady_clock::now();
        if (now - window->last_focus_assert < kFocusAssertDebounce)
            return;
        window->last_focus_assert = now;

        task_id = display->card_focus_target(tid);
        appID = window->appID;
    }

    /* Off the mutex: setFocusedTask is a binder call, and hwc_set waits for
     * windowsMutex while holding the adapter lock. */
    ALOGI("%s on %s#%d while Android focus is elsewhere -> setFocusedTask",
          reason, appID.c_str(), task_id);
    force_screen_wakeup(display);
    display->task->setFocusedTask(task_id);
}

/* Per-app mode gives each card a task display area in Android (WayDroidService).
 * The host's activation is the only visibility signal it gives us, so a card the
 * host deactivates is hidden there and its apps stop; activation shows it again.
 * Older guests have no areas, and the call then changes nothing. */
static void
set_card_hidden(struct display *display, struct window *window, bool hidden)
{
    if (display->task_input == nullptr || window->taskID == "none" || window->taskID == "0")
        return;
    uint32_t card = std::stoul(window->taskID);
    if (hidden) {
        auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        display->raise_quiet_until_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                until.time_since_epoch()).count());
    }
    auto ret = display->task_input->setTaskHidden(card, hidden);
    if (!ret.isOk())
        ALOGW("setTaskHidden(%u, %d): %s", card, hidden, ret.description().c_str());
    else
        ALOGI("Card %s#%u %s", window->appID.c_str(), card,
              !static_cast<bool>(ret) ? "has no area" : hidden ? "hidden" : "shown");
}

/* Whether this window's size may be taken as the Android display's size: the
 * full-UI window always, a task card only while the host has it activated
 * (task connections only report orientation changes of the active card). */
static bool
window_owns_display_geometry(struct window *window)
{
    if (window->conn->is_ctl)
        return true;
    return window->conn->dpy->task_streams_active && window->activated;
}

static bool accept_card_geometry(struct window *window, int32_t width, int32_t height)
{
    if (window->conn->is_ctl) return true;
    auto *display = window->conn->dpy;
    /* A card larger than the display grows it (a phone's fullscreen card, a
     * rotated or maximized one); one that fits gets an area of its size
     * instead, whatever its shape: shrinking the display would clip the
     * areas of the other windows. */
    if (!display->card_resize_pending.load()
            && width <= display->width && height <= display->height)
        return false;
    return true;
}

/* Grace before dozing once the host hides every card: covers a card switch
 * that hides one window before showing the next, and the lock screen
 * flashing over an app. */
static constexpr auto kHiddenDozeGrace = std::chrono::seconds(2);

/* (Re)start the grace timer; deactivate_worker re-checks state once it
 * expires. Safe to call repeatedly -- each call just pushes the deadline,
 * unless "extend" is false, which only ever brings it closer. */
static void
arm_deactivate_check(struct display *display, std::chrono::milliseconds grace,
                     bool extend = true)
{
    if (grace <= std::chrono::milliseconds::zero())
        return;
    std::scoped_lock lock(display->deactivate_mutex);
    auto deadline = std::chrono::steady_clock::now() + grace;
    if (!extend && display->deactivate_armed && display->deactivate_deadline < deadline)
        return;
    display->deactivate_deadline = deadline;
    display->deactivate_armed = true;
    display->deactivate_cond.notify_one();
}

/* Whether the host has this card out of sight: its suspended state when it
 * reports one, otherwise focus loss is the only hint. */
static bool
card_hidden_by_host(const struct window *window)
{
    return window->conn->reports_suspended ? window->suspended : !window->activated;
}

static void
xdg_toplevel_handle_configure(void *data, struct xdg_toplevel *,
                              int32_t width, int32_t height,
                              struct wl_array *states)
{
    struct window *window = (struct window *)data;
    struct display *display = window->conn->dpy;

    bool is_activated = false;
    bool is_suspended = false;
    if (states) {
        const uint32_t *state = static_cast<const uint32_t *>(states->data);
        const size_t count = states->size / sizeof(uint32_t);
        for (size_t i = 0; i < count; i++) {
            if (state[i] == XDG_TOPLEVEL_STATE_ACTIVATED)
                is_activated = true;
            else if (state[i] == XDG_TOPLEVEL_STATE_SUSPENDED)
                is_suspended = true;
        }
    }

    /* Rising edge of ACTIVATED: the host compositor (Lomiri) just gave this
     * toplevel focus, e.g. the user tapped its entry in the staged switcher.
     * Bring the matching Android task to the front so SurfaceFlinger starts
     * streaming it again. setFocusedTask()
     * moves the task to top and resumes it. taskID "0"/"none" is the launcher /
     * full-ui surface, which has no app task to focus. */
    /* The screen_on belief can go stale (Android dozing on its own, a key
     * injection lost while the input pipe was down); then set_screen_state
     * becomes a no-op and Android never wakes again. KEY_WAKEUP is not a
     * toggle, so on real engagement force one regardless of belief — and do
     * it BEFORE setFocusedTask so the resume isn't swallowed by sleep. */
    if (is_activated && !window->activated)
        force_screen_wakeup(display);

    if (is_activated && !window->activated && display->task != nullptr
        && window->taskID != "none" && window->taskID != "0") {
        ALOGI("ACTIVATED edge for %s#%s -> setFocusedTask",
              window->appID.c_str(), window->taskID.c_str());
        // Show first: focusing a task Android has hidden leaves it stopped.
        set_card_hidden(display, window, false);
        display->task->setFocusedTask(display->card_focus_target(window->taskID));
        /* setFocusedTask is a no-op for a task that is already top and
         * resumed, so nothing here is guaranteed to produce a frame. */
        display->want_frame.store(true);
    } else if (is_activated) {
        /* Already activated, so no edge: the host re-configured a card it
         * still considers focused. Android may have moved on since. */
        reassert_task_focus(window->conn, window->surface, "activated configure");
    }

    /* Any activation edge re-evaluates screen power: a rising edge wakes
     * Android immediately (the resume needs the display awake to produce a
     * frame); a falling edge only arms the debounced doze via
     * update_screen_power, never acts synchronously -- during an A->B switch
     * B's ACTIVATED can arrive right after A's deactivation, and enter/leave
     * flapping is known. */
    bool activation_edge = is_activated != window->activated;
    bool suspended_edge = is_suspended != window->suspended;
    const bool was_hidden = card_hidden_by_host(window);

    window->activated = is_activated;
    window->suspended = is_suspended;
    if (is_activated)
        window->ever_activated = true;
    const bool hidden = card_hidden_by_host(window);

    /* Stop a card's apps while the host has it out of sight. The rising
     * ACTIVATED edge above already showed it. */
    if (hidden != was_hidden && display->task != nullptr
            && !(is_activated && activation_edge))
        set_card_hidden(display, window, hidden);

    if (activation_edge || suspended_edge)
        update_screen_power(display);

    /* Card back in sight: show the freshest frame that was withheld while it
     * was hidden (post_task_buffer stashes instead of attaching then). Not
     * before the initial configure is acked — the surface handler covers
     * that case. */
    if (was_hidden && !hidden && window->configured)
        attach_pending_stream_buffer(window);

    if (width > 1 && height > 1) {
        window->configured_width = width;
        window->configured_height = height;
        request_card_area(display, window);
    }

    if (width <= 1 || height <= 1) {
		/* Compositor is deferring to us */
        /* or invalid during calibration */
		return;
	}

    /* A task toplevel's configure describes its card, not the Android
     * display. Lomiri sizes each card differently in the spread, and a tiling
     * host resizes every card whenever any window appears, so only the window
     * that stands for the whole display may write the geometry. */
    window->owns_display_geometry = window_owns_display_geometry(window);
    if (!window->owns_display_geometry)
        return;
    if (!accept_card_geometry(window, width, height))
        return;
    /* Growing, not rotating: keep what the display already has beyond it. */
    if (!window->conn->is_ctl && display->width && display->height
            && (width > height) == (display->width > display->height)) {
        width = std::max(width, display->width);
        height = std::max(height, display->height);
    }

    display->req_width = width;
    display->req_height = height;

    if (display->height && display->width) {
        const int32_t old_width = display->width, old_height = display->height;
        choose_width_height(display, width, height);
        /* Only worth saying when we did NOT take the size we were offered
         * (persist.waydroid.width/height pin one). Echoing the size back
         * ratchets the card smaller under Lomiri: it reads the geometry as the
         * whole window, takes the decoration off again for the content, saves
         * that in its per-app window store, and starts the next launch from
         * it -- 480x400 down to 480x103 over a few app starts. */
        if (window->conn->wm_base
                && (display->width != width || display->height != height))
            xdg_surface_set_window_geometry(window->xdg_surface, 0, 0,
                                            display->width, display->height);
        /* Only a real size change warrants a hotplug. Every window creation
         * lands here with the unchanged display size, and hotplugging then is
         * not just wasted work: hwc1Invalidate takes the adapter mutex, which
         * a presenting hwc_set thread holds while waiting for windowsMutex —
         * deadlock if this handler runs on the wayland thread while
         * post_task_buffer (windowsMutex held) waits for wayland events. That
         * is also why the hotplug goes through resize_thread and never
         * straight from here. */
        if (display->width != old_width || display->height != old_height) {
            ALOGI("host resized %s#%s to %dx%d: display %dx%d -> %dx%d",
                  window->appID.c_str(), window->taskID.c_str(), width, height,
                  old_width, old_height, display->width, display->height);
            if (!window->conn->is_ctl) display->card_resize_pending.store(true);
            arm_resize_settle(display, (display->width > display->height)
                                       != (old_width > old_height));
        }
    }
}

static bool
send_key_event(display *data, uint32_t key, wl_keyboard_key_state state);

static void
xdg_toplevel_handle_close(void *data, struct xdg_toplevel *)
{
    struct window *window = (struct window *)data;
    struct display *display = window->conn->dpy;

    ALOGI("compositor closed toplevel task=%s app=%s",
          window->taskID.c_str(), window->appID.c_str());

    // simulate user input to restart idle timeout (TODO: find a better way)
    send_key_event(window->conn->dpy, 0, WL_KEYBOARD_KEY_STATE_PRESSED);
    send_key_event(window->conn->dpy, 0, WL_KEYBOARD_KEY_STATE_RELEASED);

    if (display->task != nullptr) {
        if (window->taskID != "none") {
            if (window->taskID == "0") {
                property_set("waydroid.active_apps", "none");
                display->task->removeAllVisibleRecentTasks();
            } else {
                std::vector<int> members;
                {
                    std::scoped_lock lock(display->windowsMutex);
                    for (const auto& [tid, card] : display->task_cards) {
                        if (card != window->taskID) continue;
                        auto task = display->tasks.find(tid);
                        if (task != display->tasks.end()) {
                            task->second.closing = true;
                            task->second.closing_since = std::chrono::steady_clock::now();
                        }
                        members.push_back(std::stoi(tid));
                    }
                }
                for (int task : members) display->task->removeTask(task);
                display->task->removeTask(stoi(window->taskID));
            }
        }
    }

    std::scoped_lock lock(window->conn->dpy->windowsMutex);
    std::string key;
    if (window->taskID != "0" && window->taskID != "none") {
        key = window->taskID;
        /* Two-phase close: the card is gone host-side, but the task entry
         * stays marked closing until WMS confirms with taskRemoved, so
         * teardown frames (or a reused task ID) can't recreate it. */
        auto &task = display->tasks[key];
        if (task.appID.empty())
            task.appID = window->appID;
        task.closing = true;
        task.closing_since = std::chrono::steady_clock::now();

        /* With a connection per task the connection is the session, so a
         * closed card tears the whole thing down, not just the window. We are
         * on that connection's own dispatch thread: quiescing it here is
         * safe, and the worker's join cannot outrun this handler. */
        if (detach_task_conn(display, (uint32_t)stoul(key)))
            return;
    } else {
        key = window->appID;
    }
    display->windows.erase(key);

    /* The shell may have dropped the app entry backing this connection
     * (qtmir authorizes clients only at connect time), never presenting our
     * windows again. Kill the socket; hwc_set reconnects. Not needed with
     * shells that keep the session presentable. */
    if (display->windows.size() == 0 && display->ctl->wl_alive.load() &&
            property_get_bool("persist.waydroid.reconnect_on_close", true)) {
        ALOGI("last toplevel closed by compositor, forcing wayland reconnect");
        shutdown(wl_display_get_fd(display->ctl->display), SHUT_RDWR);
    }
}

static void
xdg_toplevel_handle_configure_bounds(void *, struct xdg_toplevel *, int32_t, int32_t)
{
}

static void
xdg_toplevel_handle_wm_capabilities(void *, struct xdg_toplevel *, struct wl_array *)
{
}

static const struct xdg_toplevel_listener xdg_toplevel_listener = {
    xdg_toplevel_handle_configure,
    xdg_toplevel_handle_close,
    xdg_toplevel_handle_configure_bounds,
    xdg_toplevel_handle_wm_capabilities,
};

void
shell_surface_ping(void *, struct wl_shell_surface *shell_surface, uint32_t serial)
{
    wl_shell_surface_pong(shell_surface, serial);
}

void
shell_surface_configure(void *data, struct wl_shell_surface *, uint32_t, int32_t width, int32_t height)
{
    struct window *window = (struct window *)data;
    struct display *display = window->conn->dpy;

    window->configured = true;

    window->owns_display_geometry = window_owns_display_geometry(window);
    if (!window->owns_display_geometry)
        return;

    if (!accept_card_geometry(window, width, height))
        return;

    if (width > 1 && height > 1) {
        display->req_width = width;
        display->req_height = height;
	}

    if (display->height && display->width) {
        choose_width_height(display, width, height);
        if (!window->conn->is_ctl) display->card_resize_pending.store(true);
        arm_resize_settle(display);
    }
}

void
shell_surface_popup_done(void *, struct wl_shell_surface *)
{
}

struct wl_shell_surface_listener shell_surface_listener = {
	&shell_surface_ping,
	&shell_surface_configure,
	&shell_surface_popup_done
};


BufferTransform hwc_transform_to_buffer_transform(uint32_t hwc_transform) {
    switch (hwc_transform) {
        case 0:
            return BufferTransform::Normal;
        case HWC_TRANSFORM_FLIP_H:
            return BufferTransform::Flip_Rot_180;
        case HWC_TRANSFORM_FLIP_V:
            return BufferTransform::Flip;
        case HWC_TRANSFORM_ROT_90:
            return BufferTransform::Rot_90;
        case HWC_TRANSFORM_ROT_180:
            return BufferTransform::Rot_180;
        case HWC_TRANSFORM_ROT_270:
            return BufferTransform::Rot_270;
        case HWC_TRANSFORM_FLIP_H_ROT_90:
            return BufferTransform::Flip_Rot_270;
        case HWC_TRANSFORM_FLIP_V_ROT_90:
            return BufferTransform::Flip_Rot_90;
        default:
            ALOGE("Invalid hwc_transform: %" PRIu32, hwc_transform);
            abort();
    }
}

void surface_context::attach_buffer(std::shared_ptr<buffer> buf) {
    attached_buffer = std::move(buf);
    wl_surface_attach(surface, attached_buffer ? attached_buffer->wl_buffer : nullptr, 0, 0);
}

void surface_context::damage_surface(int32_t x, int32_t y, int32_t width, int32_t height) {
    wl_surface_damage(surface, x, y, width, height);
}

void surface_context::set_buffer_transform(BufferTransform transform) {
    wl_surface_set_buffer_transform(surface, static_cast<int32_t>(transform));
}

void surface_context::set_buffer_scale(double d_scale) {
    assert(!viewport);

    // Usually with no viewporter the scale is guaranteed to be integer
    // When supports_cursor_viewport == false, this might not be the case
    // thus use ceil anyway
    int32_t scale = static_cast<int32_t>(ceil(d_scale));
    wl_surface_set_buffer_scale(surface, scale);
}

void surface_context::set_crop(hwc_frect_t crop) {
    assert(viewport);

    float x = fmax(0, crop.left);
    float y = fmax(0, crop.top);
    float width = fmax(1, crop.right - crop.left);
    float height = fmax(1, crop.bottom - crop.top);

    wp_viewport_set_source(viewport,
                           wl_fixed_from_double(x),
                           wl_fixed_from_double(y),
                           wl_fixed_from_double(width),
                           wl_fixed_from_double(height));
}

void surface_context::set_display_frame(hwc_rect_t rect, double scale) {
    assert(viewport);

    int width = static_cast<int>(ceil((rect.right - rect.left) / scale));
    int height = static_cast<int>(ceil((rect.bottom - rect.top) / scale));

    wp_viewport_set_destination(viewport,
                                std::max(1, width),
                                std::max(1, height));
}

void window::reset_per_set_state() {
    lastLayer = 0;
}

void window::set_maximize(bool enabled) {
    if (xdg_toplevel) {
        if (enabled) {
            xdg_toplevel_set_maximized(xdg_toplevel);
        } else {
            xdg_toplevel_unset_maximized(xdg_toplevel);
        }
    } else {
        assert(shell_surface);
        if (enabled) {
            wl_shell_surface_set_maximized(shell_surface, conn->output);
        } else {
            ALOGW("wl_shell_surface: does not support un-maximizing");
        }
    }
}

void window::set_title(const char* title) {
    if (xdg_toplevel) {
        xdg_toplevel_set_title(xdg_toplevel, title);
    } else {
        assert(shell_surface);
        wl_shell_surface_set_title(shell_surface, title);
    }
}

void window::set_app_id(std::string appID) {
    this->appID = std::move(appID);
    if (xdg_toplevel) {
        const std::string &wayland_app_id = [&](){
            if (this->appID != "Waydroid") {
                return "waydroid." + this->appID;
            } else {
                return this->appID;
            }
        }();
        xdg_toplevel_set_app_id(xdg_toplevel, wayland_app_id.c_str());
    }
}

void window::minimize() {
    if (xdg_toplevel) {
        xdg_toplevel_set_minimized(xdg_toplevel);
        wl_surface_commit(surface); // unclear if this is required
        wl_display_flush(conn->display);
    }
}

window::~window() {
    if (xdg_toplevel)
        xdg_toplevel_destroy(xdg_toplevel);
    if (xdg_surface)
        xdg_surface_destroy(xdg_surface);
    if (shell_surface)
        wl_shell_surface_destroy(shell_surface);
    if (bg_buffer)
        wl_buffer_destroy(bg_buffer);
    if (idle_inhibitor)
        zwp_idle_inhibitor_v1_destroy(idle_inhibitor);

    /* Children go before the surfaces they are attached to. */
    scene.clear();
    layers.clear();
    if (dedicated_background_surface) {
        if (viewport)
            wp_viewport_destroy(viewport);
        if (surface) {
            wl_surface_set_user_data(surface, nullptr);
            wl_surface_destroy(surface);
        }
        if (locked_pointer)
            zwp_locked_pointer_v1_destroy(locked_pointer);
    }

    wl_display_flush(conn->display);
}

static void fractional_scale_handle_preferred_scale(void *data, struct wp_fractional_scale_v1 *,
            uint32_t scale_times_120) {
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    if (!conn->viewporter) {
        // We should always have the viewporter if we have the fractional scale manager
        // but for debugging purpuses we may decide to disable one
        return;
    }
    display->scale = scale_times_120 / 120.0;
    display->scale_is_fractional = true;
}

static const struct wp_fractional_scale_v1_listener fractional_scale_listener = {
    .preferred_scale = fractional_scale_handle_preferred_scale
};

/* Track which outputs a toplevel is shown on. A compositor that minimizes or
 * fully occludes a surface sends leave for its output(s); when a window is on
 * zero outputs it is off-screen. Drives Android screen power (see
 * update_screen_power). Reliability of leave-on-minimize is compositor
 * dependent; the suspended state (xdg-shell v6+) is the precise signal. */
static void
surface_handle_enter(void *data, struct wl_surface *, struct wl_output *)
{
    auto *window = static_cast<struct window *>(data);
    window->outputs_entered++;
    window->ever_shown = true;
    update_screen_power(window->conn->dpy);
}

static void
surface_handle_leave(void *data, struct wl_surface *, struct wl_output *)
{
    auto *window = static_cast<struct window *>(data);
    if (window->outputs_entered > 0)
        window->outputs_entered--;
    update_screen_power(window->conn->dpy);
}

/* Only enter/leave are wired; preferred_buffer_scale/transform (wl_surface v6)
 * are left unset and never fire because wl_compositor is bound at version <= 5.
 * Designated initializers keep this valid whether libwayland's listener struct
 * has the v1 (2-field) or v6 (4-field) layout. */
static const struct wl_surface_listener surface_listener = {
    .enter = surface_handle_enter,
    .leave = surface_handle_leave,
};

std::unique_ptr<window>
window::create(struct wl_conn *conn, bool use_subsurfaces, std::string appID, std::string taskID, hwc_color_t color, bool sync_configure)
{
    struct display *display = conn->dpy;
    std::unique_ptr<window> window { new struct window() };
    if (!window)
        return nullptr;

    window->conn = conn;
    ALOGI("creating toplevel task=%s app=%s", taskID.c_str(), appID.c_str());
    window->surface = wl_compositor_create_surface(conn->compositor);
    wl_surface_set_user_data(window->surface, window.get());
    wl_surface_add_listener(window->surface, &surface_listener, window.get());
    if (conn->viewporter)
        window->viewport = wp_viewporter_get_viewport(conn->viewporter, window->surface);
    window->taskID = std::move(taskID);
    window->dedicated_background_surface = true;
    window->bg_buffer = nullptr;

    int fd = syscall(SYS_memfd_create, "buffer", 0);
    ftruncate(fd, 4);
    void *shm_data = mmap(NULL, 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (shm_data == MAP_FAILED) {
        ALOGE("mmap failed");
        close(fd);
        exit(1);
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(conn->shm, fd, 4);
    close(fd);

    /* Is this the first window created? Only ctl ever calibrates: hwc_open
     * creates its bootstrap toplevel before the HIDL services are registered,
     * so the display is already sized by the time any task can post. */
    bool calibrating = conn->is_ctl && (!display->height || !display->width);

    wp_fractional_scale_v1* fs = nullptr;
    if (calibrating && conn->fractional_scale_manager) {
        // Mir can send the initial scale when the maximized surface enters
        // an output, before the first configure roundtrip completes.
        fs = wp_fractional_scale_manager_v1_get_fractional_scale(
                conn->fractional_scale_manager, window->surface);
        wp_fractional_scale_v1_add_listener(fs, &fractional_scale_listener, conn);
    }

    if (conn->wm_base) {
        window->xdg_surface =
                xdg_wm_base_get_xdg_surface(conn->wm_base, window->surface);
        assert(window->xdg_surface);
        xdg_surface_add_listener(window->xdg_surface,
                                     &xdg_surface_listener, window.get());

        window->xdg_toplevel = xdg_surface_get_toplevel(window->xdg_surface);
        assert(window->xdg_toplevel);
        xdg_toplevel_add_listener(window->xdg_toplevel, &xdg_toplevel_listener, window.get());
    } else if (conn->shell) {
        window->shell_surface =
            wl_shell_get_shell_surface(conn->shell, window->surface);
        assert(window->shell_surface);
        wl_shell_surface_add_listener(window->shell_surface, &shell_surface_listener, window.get());
        wl_shell_surface_set_toplevel(window->shell_surface);
    } else {
        abort();
    }

    // Set title
    if (appID != "Waydroid" && display->task) {
        const hidl_string appID_hidl(appID);
        display->task->getAppName(appID_hidl, [&](const hidl_string &value){
            window->set_title(value.c_str());
        });
    } else {
        window->set_title(appID.c_str());
    }
    // Set appID
    window->set_app_id(std::move(appID));

    /* Maximize must come after title/app_id: Mir handles set_maximized
     * immediately and creates the scene surface right there, so anything not
     * yet sent is missing from the creation params. qtmir snapshots app_id at
     * surface creation and ignores later changes, leaving the window
     * mislabeled under the generic "Waydroid" app. */
    if (display->isMaximized || calibrating) {
        window->set_maximize(true);
    }

    wl_surface_commit(window->surface);
    if (sync_configure) {
        // Wait for first configure event
        do {
            wl_display_roundtrip(conn->display);
        } while (!window->configured);
    } else {
        wl_display_flush(conn->display);
    }

    if (calibrating) {
        // Some compositors fail to give us a window size or scale without a buffer attached
        // See: https://github.com/swaywm/sway/issues/2176
        // Some other compositors may refine the window size after a buffer is attached (Hyprland)
        // Try second configure event, with buffer attached
        struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
        wl_surface_attach(window->surface, buf, 0, 0);
        if (window->viewport && display->req_width && display->req_height)
            wp_viewport_set_destination(window->viewport, display->req_width, display->req_height);
        wl_surface_commit(window->surface);
        wl_display_roundtrip(conn->display);

        if (fs) {
            wp_fractional_scale_v1_destroy(fs);
        }

        // If after all of this we still did not receive a proper configure event,
        // fallback to using the full output size.
        // NOTICE: full_width and full_heigth should be in compositor logical size!
        if (!display->req_height)
            display->req_height = display->full_height / display->scale;
        if (!display->req_width)
            display->req_width = display->full_width / display->scale;

        finished_calibrating(display);
        if (!display->isMaximized)
            window->set_maximize(false);
    }

    /* Only the window that stands for the whole display may describe itself
     * with the display size; a task card is whatever size the host gave it,
     * and claiming the display size here is what starts the shrink ratchet
     * (see xdg_toplevel_handle_configure). */
    if (conn->wm_base && (calibrating || taskID == "0" || taskID == "none"))
        xdg_surface_set_window_geometry(window->xdg_surface, 0, 0, display->width, display->height);

    struct wl_region *region = wl_compositor_create_region(conn->compositor);
    /* A transparent full-display window must not eat input. A task card keeps
     * its input region: qtmir delivers the pointer only inside the root
     * surface's input bounds, so an empty one never sees a click. */
    if (color.a == 0 && (taskID == "0" || taskID == "none")) {
        wl_surface_set_input_region(window->surface, region);
        wl_region_destroy(region);
    } else if (color.a == 0) {
        wl_region_destroy(region);
    }
    if (color.a == 255) {
        wl_region_add(region, 0, 0, display->width, display->height);
        wl_surface_set_opaque_region(window->surface, region);
        wl_region_destroy(region);
    }

    // TODO: Fix background when viewport is not supported
    // No subsurface background for us!
    if (!conn->subcompositor ||
        !conn->viewporter ||
        property_get_bool("persist.waydroid.no_background_subsurface", false)) {
        window->dedicated_background_surface = false;
        window->layers.emplace_back(window->surface, window->viewport);
        wl_shm_pool_destroy(pool);
        wl_surface_commit(window->surface);
        return window;
    } else if (!use_subsurfaces) {
        /* If we do not use subsurfaces for compositing create at least one for the window content
         * This surface should be desync so that we don't need to send commits for the background surface.
         * Since the surface's position will always be (0,0) committing the parent surface is not required then*/
        window->create_new_layer();
        wl_subsurface_set_desync(window->layers[0].subsurface);
    }

    uint32_t *buf = (uint32_t*)shm_data;
    *buf = color.a << 24 | color.r << 16 | color.g << 8 | color.b;
    window->bg_buffer = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);

    wl_surface_attach(window->surface, window->bg_buffer, 0, 0);
    wl_surface_damage(window->surface, 0, 0, INT32_MAX, INT32_MAX);
    wp_viewport_set_source(window->viewport, wl_fixed_from_int(0), wl_fixed_from_int(0), wl_fixed_from_int(1), wl_fixed_from_int(1));
    /* The configure handler may already have sized a card's root; this
     * commit must not undo that, qtmir scales the window by the root. */
    if (!conn->is_ctl && window->configured_width > 1)
        wp_viewport_set_destination(window->viewport, window->configured_width,
                                    window->configured_height);
    else
        wp_viewport_set_destination(window->viewport, display->width, display->height);
    wl_surface_commit(window->surface);

    return window;
}

surface_context::surface_context(wl_surface *surface, wp_viewport *viewport) : surface(surface), viewport(viewport) {}
surface_context::~surface_context() {
    if (viewport)
        wp_viewport_destroy(viewport);
    if (surface)
        wl_surface_destroy(surface);
}
surface_context::surface_context(surface_context&& other) : surface(other.surface), viewport(other.viewport),
        attached_buffer(std::move(other.attached_buffer)) {
    other.surface = nullptr;
    other.viewport = nullptr;
}
surface_context& surface_context::operator=(surface_context&& rhs) {
    if (viewport)
        wp_viewport_destroy(viewport);
    if (surface)
        wl_surface_destroy(surface);

    surface = rhs.surface;
    viewport = rhs.viewport;
    attached_buffer = std::move(rhs.attached_buffer);

    rhs.surface = nullptr;
    rhs.viewport = nullptr;

    return *this;
}

window::layer::layer(wl_surface *surface, wp_viewport *viewport, wl_subsurface *subsurface) : surface_context(surface, viewport), subsurface(subsurface) {}
window::layer::~layer() {
    if (subsurface)
        wl_subsurface_destroy(subsurface);
    if (locked_pointer)
        zwp_locked_pointer_v1_destroy(locked_pointer);
}
window::layer::layer(window::layer&& other) :
        surface_context(std::move(static_cast<surface_context&>(other))),
        subsurface(other.subsurface),
        locked_pointer(other.locked_pointer) {
    other.subsurface = nullptr;
    other.locked_pointer = nullptr;
}
window::layer& window::layer::operator=(window::layer&& rhs) {
    if (subsurface)
        wl_subsurface_destroy(subsurface);
    if (locked_pointer)
        zwp_locked_pointer_v1_destroy(locked_pointer);

    subsurface = rhs.subsurface;
    locked_pointer = rhs.locked_pointer;

    rhs.subsurface = nullptr;
    rhs.locked_pointer = nullptr;

    surface_context::operator=(std::move(rhs));

    return *this;
}

void window::layer::set_position(int32_t x, int32_t y) {
    assert(subsurface || (x == 0 && y == 0));
    if (subsurface) {
        wl_subsurface_set_position(subsurface, x, y);
    }
}

window::layer& window::get_next_layer() {
    if (lastLayer >= layers.size()) {
        assert(lastLayer == layers.size());
        create_new_layer();
    }
    return layers[lastLayer++];
}

window::layer& window::create_new_layer() {
    wl_surface *surface = wl_compositor_create_surface(conn->compositor);
    /* Input on a task card arrives on the content subsurface; tag it so the
     * lookup does not have to scan every window. */
    wl_surface_set_user_data(surface, this);
    wl_subsurface *subsurface = wl_subcompositor_get_subsurface(conn->subcompositor, surface, this->surface);
    wp_viewport *viewport = nullptr;
    if (conn->viewporter)
        viewport = wp_viewporter_get_viewport(conn->viewporter, surface);

    return layers.emplace_back(surface, viewport, subsurface);
}

static int
ensure_pipe(struct display* display, int input_type)
{
    if (display->input_fd[input_type] == -1) {
        /* Two connections' dispatch threads can reach this at once; without
         * the lock one of the two opens leaks. */
        std::scoped_lock lock(display->input_mutex);
        if (display->input_fd[input_type] != -1)
            return 0;
        display->input_fd[input_type] = open(INPUT_PIPE_NAME[input_type], O_WRONLY | O_NONBLOCK);
        if (display->input_fd[input_type] == -1) {
            ALOGE("Failed to open pipe to InputFlinger: %s", strerror(errno));
            return -1;
        }
    }
    return 0;
}

#define ADD_EVENT(type_, code_, value_)            \
    event[n].time.tv_sec = rt.tv_sec;              \
    event[n].time.tv_usec = rt.tv_nsec / 1000;     \
    event[n].type = type_;                         \
    event[n].code = code_;                         \
    event[n].value = value_;                       \
    n++;

/* Returns whether the event actually reached InputFlinger. Callers that
 * change Android's power state need to know: an injection lost to a pipe that
 * is not up leaves Android running while we believe it is asleep. */
static bool
send_key_event(display *data, uint32_t key, wl_keyboard_key_state state)
{
    struct display* display = (struct display*)data;
    struct input_event event[1];
    struct timespec rt;
    unsigned int res, n = 0;

    if (key >= display->keysDown.size()) {
        ALOGE("Invalid key: %u", key);
        return false;
    }

    if (ensure_pipe(display, INPUT_KEYBOARD))
        return false;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }
    ADD_EVENT(EV_KEY, key, state);

    res = write(display->input_fd[INPUT_KEYBOARD], &event, sizeof(event));
    if (res < sizeof(event)) {
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
        return false;
    }
    display->keysDown[(uint8_t)key] = state;
    return true;
}

/* How long a freshly-mapped window keeps the Android display awake while it
 * waits to be shown. Cold starts draw in well under a second once the display
 * is awake; the bound only guards against a window that never appears. */
static constexpr auto kNewWindowAwakeGrace = std::chrono::seconds(10);

static bool any_window_visible(struct display *display) {
    auto now = std::chrono::steady_clock::now();
    for (auto const& [key, w] : display->windows) {
        (void)key;
        if (!w)
            continue;
        if (w->outputs_entered > 0 && !w->suspended)
            return true;
        /* A just-launched app hasn't been shown yet, so outputs_entered == 0.
         * If we let the display sleep now it can never draw its first frame (a
         * dozed display pauses rendering), the compositor never shows it, and
         * its card is stranded on the splash. Keep the display awake until it
         * has been shown once, bounded by kNewWindowAwakeGrace. */
        if (!w->ever_shown && now - w->created_at < kNewWindowAwakeGrace)
            return true;
    }
    return false;
}

static void set_screen_state(struct display *display, bool on) {
    if (display->screen_on == on)
        return;
    display->screen_on = on;
    /* Before the key, so the screen-off animation is never attached. */
    display->dozing.store(!on);
    ALOGI("waydroid: host visibility/engagement changed, turning Android screen %s",
          on ? "on" : "off");
    /* Inject KEY_SLEEP/KEY_WAKEUP. Android's PhoneWindowManager routes these
     * through goToSleep/wakeUp, so hidden apps powersave (doze) while their
     * processes stay alive to receive notifications. HAL-internal: uses the
     * existing input pipe, so no binder call and no DEVICE_POWER permission
     * are needed. Unlike KEY_POWER these are not toggles, so a lost injection
     * (input pipe not up yet during early boot) cannot invert the state. */
    uint32_t key = on ? KEY_WAKEUP : KEY_SLEEP;
    bool sent = send_key_event(display, key, WL_KEYBOARD_KEY_STATE_PRESSED);
    sent = send_key_event(display, key, WL_KEYBOARD_KEY_STATE_RELEASED) && sent;
    if (!on && !sent) {
        /* The sleep never reached Android (input pipe not up). It is still
         * drawing, so keeping its frames off the cards would freeze them for
         * good rather than for the doze. */
        ALOGW("waydroid: KEY_SLEEP was not delivered, not freezing cards");
        display->dozing.store(false);
    }
}

/* Now and then qtmir never binds a new task connection to its app (seen
 * right after a session start): the window stays behind the splash and is
 * never activated, and relaunching does not help. Reopen it once. */
static void
watch_raise(struct display *display, struct wl_conn *conn, const std::string &key)
{
    static std::mutex retried_mutex;
    static std::set<std::string> retried;
    {
        std::scoped_lock lock(retried_mutex);
        if (retried.count(key))
            return;
    }
    std::thread([display, conn, key]() {
        std::this_thread::sleep_for(std::chrono::seconds(3));
        std::scoped_lock lock(display->windowsMutex);
        /* Still the same connection: a detach would have removed the window. */
        auto win = display->windows.find(key);
        if (win == display->windows.end() || win->second->conn != conn
                || win->second->ever_activated)
            return;
        auto task = display->tasks.find(key);
        if (task == display->tasks.end() || !task->second.focused)
            return;
        {
            std::scoped_lock retried_lock(retried_mutex);
            if (!retried.insert(key).second)
                return;
        }
        ALOGW("task %s: host never activated its window, reopening the connection", key.c_str());
        conn->wl_alive.store(false);
        display->want_frame.store(true);
    }).detach();
}

/* An activation token is a round trip: the host answers with a string, and
 * only then can we ask for the raise. The window may be gone by then, so
 * carry its identity rather than its pointer. */
struct pending_activation {
    struct wl_conn *conn;
    std::string key;
};

static void
activation_token_done(void *data, struct xdg_activation_token_v1 *token,
                      const char *token_str)
{
    auto *pending = (struct pending_activation *)data;
    struct display *display = pending->conn->dpy;

    {
        std::scoped_lock lock(display->windowsMutex);
        auto it = display->windows.find(pending->key);
        if (it != display->windows.end() && it->second->conn == pending->conn
                && pending->conn->activation) {
            ALOGI("asking the host to raise %s", pending->key.c_str());
            xdg_activation_v1_activate(pending->conn->activation, token_str,
                                       it->second->surface);
            wl_display_flush(pending->conn->display);
            if (!pending->conn->is_ctl)
                watch_raise(display, pending->conn, pending->key);
        }
    }

    xdg_activation_token_v1_destroy(token);
    delete pending;
}

static const struct xdg_activation_token_v1_listener activation_token_listener = {
    activation_token_done,
};

/* Android switching tasks by itself (a launch, an intent, a notification tap)
 * leaves the host card exactly where it was: nothing in xdg-shell lets a
 * client raise itself, which is what xdg_activation exists for. Mir 1.8 does
 * not implement it, so this is inert under Lomiri and works on wlroots and
 * KWin. A serial we were given for a real input event is the compositor's
 * focus-stealing check; without one a host may only mark the card urgent. */
static bool
raise_is_quiet(struct display *display, const std::string &key)
{
    int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now >= display->raise_quiet_until_ns.load())
        return false;
    ALOGI("not raising %s: focus moved by a card we just hid", key.c_str());
    return true;
}

/* A launch focuses its task before SurfaceFlinger has composed anything for
 * it, so there is no card to raise yet. Remember the task and raise its window
 * when it is created. Caller must hold windowsMutex. */
void note_pending_raise(struct display *display, const std::string &taskID)
{
    if (raise_is_quiet(display, taskID))
        return;
    display->pending_raise_tid = taskID;
}

void take_pending_raise(struct display *display, struct window *window)
{
    if (display->pending_raise_tid.empty()
            || display->pending_raise_tid != window->taskID)
        return;
    display->pending_raise_tid.clear();
    request_window_activation(window);
}

void request_window_activation(struct window *window)
{
    struct wl_conn *conn = window->conn;

    if (!conn->activation || !window->xdg_toplevel || window->activated)
        return;

    /* Keyed as open_windows keys it: a task by its id, anything else by app. */
    const std::string &key = (window->taskID != "0" && window->taskID != "none")
            ? window->taskID : window->appID;
    if (raise_is_quiet(conn->dpy, key))
        return;
    auto *pending = new pending_activation{conn, key};
    auto *token = xdg_activation_v1_get_activation_token(conn->activation);
    xdg_activation_token_v1_add_listener(token, &activation_token_listener, pending);
    xdg_activation_token_v1_set_surface(token, window->surface);
    if (conn->seat) {
        uint32_t serial = conn->keyboard_enter_serial ? conn->keyboard_enter_serial
                                                     : conn->pointer_enter_serial;
        if (serial)
            xdg_activation_token_v1_set_serial(token, serial, conn->seat);
    }
    xdg_activation_token_v1_commit(token);
    wl_display_flush(conn->display);
}

/* Belief-independent wake: KEY_WAKEUP is idempotent, so when the user
 * demonstrably engages a window we can always send one, curing any
 * screen_on-vs-reality desync (observed: Android asleep under an awake,
 * card-showing host shell, which no edge could ever fix). */
void force_screen_wakeup(struct display *display) {
    std::scoped_lock lock(display->windowsMutex);
    if (!display->screen_on)
        ALOGI("waydroid: engagement while believed asleep, waking normally");
    else
        ALOGI("waydroid: engagement wake (belief=on), sending KEY_WAKEUP anyway");
    display->screen_on = true;
    display->dozing.store(false);
    send_key_event(display, KEY_WAKEUP, WL_KEYBOARD_KEY_STATE_PRESSED);
    send_key_event(display, KEY_WAKEUP, WL_KEYBOARD_KEY_STATE_RELEASED);
}

/* Whether any window justifies keeping Android resumed: the host has one
 * focused (ACTIVATED), one is too fresh to have been focused yet (mirrors the
 * any_window_visible grace), or Android itself asked to stay awake through
 * a window's screen hold (video playback, PiP). The hold counts even when no
 * zwp_idle_inhibitor_v1 could be created for it -- Mir offers no such
 * protocol, so on Lomiri the flag is the only record of the request. */
static bool any_window_engaged(struct display *display) {
    auto now = std::chrono::steady_clock::now();
    for (auto const& [key, w] : display->windows) {
        (void)key;
        if (!w)
            continue;
        if (w->activated || w->hold_screen || w->idle_inhibitor)
            return true;
        if (now - w->created_at < kNewWindowAwakeGrace)
            return true;
    }
    return false;
}

/* Recompute whether anything is on-screen and flip Android's screen power to
 * match. Safe to call from either the wayland thread or the compose thread:
 * windowsMutex is recursive, so re-entry during window::create's roundtrip
 * (which runs under the compose thread's lock) is fine.
 *
 * Beyond visibility, engagement gates the screen: windows that are visible
 * but all deactivated (host on its shell/drawer, cards in the spread) must
 * not keep the top task RESUMED forever -- an ATM-side relaunch of an
 * already-top RESUMED task is a no-op that never produces a frame, so the
 * relaunch would hang on the host's splash. Dozing pauses the task in place
 * (no focus/window switch Android-side), and the next ACTIVATED edge wakes
 * and genuinely resumes it. The doze is never taken synchronously, only via
 * deactivate_worker after unfocused_doze_grace(). */
void update_screen_power(struct display *display) {
    std::scoped_lock lock(display->windowsMutex);
    if (!any_window_visible(display)) {
        if (display->screen_on)
            arm_deactivate_check(display, kHiddenDozeGrace, false);
    } else if (any_window_engaged(display)) {
        set_screen_state(display, true);
    } else if (display->screen_on) {
        /* Visible but nothing engaged: debounce, then doze if it stays so. */
        arm_deactivate_check(display, unfocused_doze_grace());
    }
}

/* Runs on deactivate_thread once the grace expires: doze only if nothing got
 * (re)engaged meanwhile. Re-checking current state here is what makes A->B
 * switch races and activation flapping cancel the doze naturally. */
static void deactivate_settled_check(struct display *display) {
    std::scoped_lock lock(display->windowsMutex);
    if (!display->screen_on)
        return;
    if (any_window_visible(display) && any_window_engaged(display))
        return;
    set_screen_state(display, false);
}

static void
deactivate_worker(struct display *display)
{
    std::unique_lock<std::mutex> lock(display->deactivate_mutex);
    while (!display->deactivate_quit) {
        if (!display->deactivate_armed) {
            display->deactivate_cond.wait(lock);
            continue;
        }
        display->deactivate_cond.wait_until(lock, display->deactivate_deadline);
        if (display->deactivate_quit)
            break;
        /* The deadline may have been pushed forward while we slept. */
        if (std::chrono::steady_clock::now() < display->deactivate_deadline)
            continue;
        display->deactivate_armed = false;
        lock.unlock();
        deactivate_settled_check(display);
        lock.lock();
    }
}

/* Runs on resize_thread once the size has stopped moving. Sizing itself
 * already happened in the configure handler, so this only tells Android. */
static void
resize_worker(struct display *display)
{
    std::unique_lock<std::mutex> lock(display->resize_mutex);
    while (!display->resize_quit) {
        if (!display->resize_armed) {
            display->resize_cond.wait(lock);
            continue;
        }
        display->resize_cond.wait_until(lock, display->resize_deadline);
        if (display->resize_quit)
            break;
        /* The deadline may have been pushed forward while we slept. */
        if (std::chrono::steady_clock::now() < display->resize_deadline)
            continue;
        display->resize_armed = false;
        bool settled = display->width == display->resize_width
                && display->height == display->resize_height;
        lock.unlock();
        /* A configure that landed after the deadline re-arms; leave it to it. */
        if (settled) {
            display->card_resize_pending.store(false);
            do_hotplug(display);
            /* Whether a card fills the display depends on the display. */
            std::scoped_lock wlock(display->windowsMutex);
            for (auto &[key, w] : display->windows)
                if (w->configured_width > 1)
                    request_card_area(display, w.get());
        }
        lock.lock();
    }
}

/* wl_buffer.release for a task-stream slot. Userdata is the connection, not
 * the slot: a slot (and its window) can be destroyed while the compositor
 * still holds the buffer, so we look the slot up by wl_buffer instead. */
static void
task_stream_buffer_release(void *data, struct wl_buffer *wl_buf)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    std::scoped_lock lock(display->windowsMutex);
    for (auto &[taskId, stream] : display->task_streams) {
        /* A task connection carries only its own task's buffers. Comparing
         * the wl_buffer alone is not enough across connections: a freed
         * proxy's address can come back from another one's next import. */
        if (!conn->is_ctl && taskId != conn->task_id)
            continue;
        for (auto &[slot, sb] : stream.slots) {
            if (sb.buf && sb.buf->wl_buffer == wl_buf && sb.buf->conn == conn) {
                if (!conn->sends_buffer_release) {
                    /* Slots attached until now were already released by
                     * synthesis; this release belongs to one of those. */
                    ALOGI("task %u: compositor sends wl_buffer.release, no longer synthesizing it",
                          taskId);
                    conn->sends_buffer_release = true;
                    return;
                }
                /* Zero: an attach from before real releases were noticed. */
                if (sb.unreleased == 0 || --sb.unreleased > 0)
                    return;
                if (slot != stream.attached_slot && sb.busy) {
                    sb.busy = false;
                    stream.released.push_back(slot);
                    std::erase(stream.held, slot);
                }
                return;
            }
        }
    }
}

/* The connection carrying a task's frames: its own in per-task mode, ctl
 * otherwise. Returns null when the task's connection is not up yet or has
 * died -- the caller must then not stream this task for now. Caller holds
 * windowsMutex. */
static struct wl_conn *
task_conn_for(struct waydroid_hwc_composer_device_1 *pdev, uint32_t taskId)
{
    struct display *display = pdev->display;
    if (!pdev->task_conns_per_task)
        return display->ctl.get();

    auto it = display->task_conns.find(taskId);
    if (it == display->task_conns.end()) {
        request_task_conn(display, taskId);
        return nullptr;
    }

    if (!it->second->wl_alive) {
        /* The host ended this task's session. Drop the connection and open a
         * fresh one; every other task is untouched. */
        ALOGI("task %u: connection lost, reopening", taskId);
        detach_task_conn(display, taskId);
        request_task_conn(display, taskId);
        return nullptr;
    }

    return it->second.get();
}

static const struct wl_buffer_listener task_stream_buffer_listener {
    task_stream_buffer_release
};

int post_task_buffer(struct waydroid_hwc_composer_device_1 *pdev, uint32_t taskId,
                     uint32_t slot, const native_handle_t *handle, uint32_t width,
                     uint32_t height, uint32_t stride, int32_t format, int fenceFd,
                     std::vector<uint32_t> *releasedSlots)
{
    struct display *display = pdev->display;
    std::scoped_lock lock(display->windowsMutex);

    if (!display->task_streams_active ||
        (!pdev->task_conns_per_task && !display->ctl->wl_alive))
        return -EAGAIN;

    const std::string tid = std::to_string(taskId);
    auto task = display->tasks.find(tid);
    if (task == display->tasks.end() || task->second.closing)
        return -ENOENT;
    /* The launcher (waydroid.blacklist_apps) never gets a card, and neither
     * do identity-less system tasks (the resync path inserts a few). */
    if (task->second.appID.empty() ||
        is_blacklisted(pdev, task->second.appID, task->second.component))
        return -ENOENT;

    auto &stream = display->task_streams[taskId];
    if (stream.scene_active) {
        /* Back from scenes: the stream buffer replaces the subsurfaces. */
        auto win = display->windows.find(tid);
        leave_task_scene(display, stream, win == display->windows.end() ? nullptr
                                                                        : win->second.get());
    }
    *releasedSlots = std::move(stream.released);
    stream.released.clear();

    /* Only ctl calibrates, and it does so in hwc_open before any post can
     * arrive; no size here means that never happened (no host compositor at
     * startup), not that we are mid-calibration. */
    if (!display->width || !display->height) {
        static std::chrono::steady_clock::time_point last_warn;
        auto now = std::chrono::steady_clock::now();
        if (now - last_warn > std::chrono::seconds(5)) {
            last_warn = now;
            ALOGW("task %u: refusing posts, the display was never calibrated", taskId);
        }
        return -EAGAIN;
    }


    struct wl_conn *conn = task_conn_for(pdev, taskId);
    if (!conn) {
        /* update_task_list leaves a task out until its connection is up, so
         * SF should not be rendering this one at all. Three refusals in a row
         * cost it a 300-frame backoff, so say when it happens. */
        static std::chrono::steady_clock::time_point last_warn;
        auto now = std::chrono::steady_clock::now();
        if (now - last_warn > std::chrono::seconds(5)) {
            last_warn = now;
            ALOGW("task %u: posted with no connection of its own; refusing", taskId);
        }
        return -EAGAIN;
    }

    window *w;
    auto it = display->windows.find(tid);
    if (it == display->windows.end()) {
        /* Lazy window creation: a task's toplevel appears with its first
         * content frame. No subsurfaces: layers[0] is the single desync
         * content surface, scaled to the window by its viewport.
         * sync_configure=false: waiting for the configure here (binder
         * thread, windowsMutex held) deadlocks against the configure
         * handler's do_hotplug (adapter mutex, held by hwc_set's thread,
         * which itself waits on windowsMutex). */
        auto win = window::create(conn, false, task->second.appID, tid, {0, 0, 0, 0},
                                  false /*sync_configure*/);
        if (!win)
            return -ENOENT;
        w = win.get();
        display->windows.add(tid, std::move(win));
        update_screen_power(display);
    } else {
        w = it->second.get();
    }
    if (w->layers.empty())
        return -EINVAL;

    auto &sb = stream.slots[slot];
    buffer_metadata md {};
    md.width = width;
    md.height = height;
    md.pixel_stride = stride;
    md.format = static_cast<uint32_t>(format);
    ino_t ino = 0;
    if (handle->numFds > 0) {
        struct stat st;
        if (fstat(handle->data[0], &st) == 0)
            ino = st.st_ino;
    }
    if (sb.buf && (sb.buf->metadata != md || sb.ino != ino)) {
        /* The caller reallocated this slot (SF restart, stream re-creation).
         * attached_buffer keeps the old content alive if it is still
         * committed; a stale busy flag must not survive the old buffer. */
        sb.buf = nullptr;
        sb.busy = false;
        sb.unreleased = 0;
        std::erase(stream.held, slot);
    }
    if (sb.busy)
        return -EBUSY;
    if (!sb.buf) {
        auto buf = create_task_wl_buffer(conn, display->gtype, md, handle,
                                         &task_stream_buffer_listener, conn);
        if (!buf)
            return -EINVAL;
        /* The handle belongs to the transport; libwayland already dup'ed the
         * fds at marshal time. */
        buf->handle = nullptr;
        sb.buf = std::move(buf);
        sb.ino = ino;
    }

    if (fenceFd >= 0)
        sync_wait(fenceFd, 3000);

    /* A deactivated card (spread open, another card focused) is being hidden
     * in Android, and its last frames are exit animation: freezing one into
     * the card is what produced zoomed/half-drawn cards. Keep the last
     * activated-state frame on screen, but stash this one -- the ACTIVATED
     * edge attaches the freshest withheld frame, so reactivation snaps to
     * current content. Android focus does not matter: each card has its own
     * task display area, so an unfocused card is still live. Only once the
     * card has content: a fresh launch posts before activation lands. */
    if (stream.attached_slot != UINT32_MAX && card_hidden_by_host(w)) {
        w->pending_stream_buffer = sb.buf;
        stream.released.push_back(slot);
        return 0;
    }

    if (!w->configured) {
        /* xdg-shell forbids attaching before the initial configure is acked;
         * the configure handler (wayland thread) attaches this buffer. */
        w->pending_stream_buffer = sb.buf;
        wl_display_flush(conn->display);
    } else {
        /* A live attach supersedes any frame stashed while deactivated. */
        w->pending_stream_buffer = nullptr;
        auto &layer = w->layers[0];
        layer.attach_buffer(sb.buf);
        layer.damage_surface(0, 0, INT32_MAX, INT32_MAX);
        if (layer.viewport)
            set_card_viewport(w, layer.viewport, sb.buf->metadata.width,
                              sb.buf->metadata.height);
        wl_surface_commit(layer.surface);
        wl_display_flush(conn->display);
        conn->health_stream_posts++;
    }

    sb.busy = true;
    if (conn->sends_buffer_release)
        sb.unreleased++;
    /* This commit supersedes the previously attached slot. Mir 2 releases it
     * once it has stopped drawing it, up to a few frames later; releasing it
     * at once let SF render into a buffer still on screen. Mir 1.x sends no
     * release at all, so there it is synthesized. */
    if (stream.attached_slot != UINT32_MAX && stream.attached_slot != slot) {
        const uint32_t prev_slot = stream.attached_slot;
        auto &prev = stream.slots[prev_slot];
        if (prev.busy && (!conn->sends_buffer_release || prev.unreleased == 0)) {
            prev.busy = false;
            stream.released.push_back(prev_slot);
        } else if (prev.busy) {
            stream.held.push_back(prev_slot);
        }
    }
    stream.attached_slot = slot;

    /* SF hears of releases only in the reply to its next post, and posts only
     * from a free slot: with none free it would stall. Free the slot that has
     * been off screen longest. 3 is SF's kSlotsPerTask. */
    constexpr size_t kSfSlots = 3;
    const bool any_free = stream.slots.size() < kSfSlots ||
            std::any_of(stream.slots.begin(), stream.slots.end(),
                        [](const auto &s) { return !s.second.busy; });
    if (!any_free && !stream.held.empty()) {
        const uint32_t oldest = stream.held.front();
        stream.held.pop_front();
        stream.slots[oldest].busy = false;
        stream.released.push_back(oldest);
    }
    /* In this reply: a stalled SF would never ask again. */
    releasedSlots->insert(releasedSlots->end(), stream.released.begin(), stream.released.end());
    stream.released.clear();
    return 0;
}

int update_task_list(struct waydroid_hwc_composer_device_1 *pdev,
                     const std::vector<uint32_t> &tasks, std::vector<uint32_t> *wanted)
{
    struct display *display = pdev->display;
    std::scoped_lock lock(display->windowsMutex);

    if (!display->task_streams_active ||
        (!pdev->task_conns_per_task && !display->ctl->wl_alive))
        return -EAGAIN;

    for (uint32_t taskId : tasks) {
        const std::string tid = std::to_string(taskId);
        auto task = display->tasks.find(tid);
        if (task == display->tasks.end() || task->second.closing)
            continue;
        if (task->second.appID.empty() ||
            is_blacklisted(pdev, task->second.appID, task->second.component))
            continue;
        /* Same condition post_task_buffer stashes on: a card that already
         * has content and is deactivated keeps its last frame, so its posts
         * would be withheld anyway. */
        auto stream = display->task_streams.find(taskId);
        const bool has_content = stream != display->task_streams.end() &&
                                 (stream->second.attached_slot != UINT32_MAX ||
                                  stream->second.scene_active);
        if (has_content) {
            auto it = display->windows.find(tid);
            if (it != display->windows.end() && card_hidden_by_host(it->second.get()))
                continue;
        } else if (display->task_events_seen && !display->card_focused(tid)) {
            /* Nothing to show and not the task in front: SurfaceFlinger has
             * no content to render for it, so wanting it only buys a
             * connection that waits for a frame that never comes. It becomes
             * wanted the moment it is focused. Needs the focus events to be
             * real -- without them nothing would ever be wanted. */
            continue;
        }
        /* Not wanted until the task has a connection to carry it. Withholding
         * it here costs one frame; refusing the post instead would cost SF's
         * 300-frame backoff. */
        if (!task_conn_for(pdev, taskId))
            continue;
        wanted->push_back(taskId);
    }
    return 0;
}

static void
keyboard_handle_keymap(void *, struct wl_keyboard *,
               uint32_t format, int fd, uint32_t size)
{
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        char* keymap_shm = (char*)mmap(NULL, size - 1, PROT_READ, MAP_PRIVATE, fd, 0);
        auto xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES);
        auto xkb_keymap = xkb_keymap_new_from_buffer(xkb_ctx, keymap_shm, size - 1,
                            XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
        const char* namep = xkb_keymap_layout_get_name(xkb_keymap, 0);
        if (namep) {
            // Try to convert XKB name to an android identifier.
            // This is not very good, for example "English (UK)" becomes "english"
            // but android understand only "english_uk" or "english_us"
            std::string layout_name(namep);
            std::string layout_id = layout_name.substr(0, layout_name.find(' '));
            std::transform(layout_id.begin(), layout_id.end(), layout_id.begin(), ::tolower);
            property_set("waydroid.keyboard_layout", layout_id.c_str());
        }

        xkb_keymap_unref(xkb_keymap);
        xkb_context_unref(xkb_ctx);
        munmap(keymap_shm, size - 1);
    }
    close(fd);
}

static void
keyboard_handle_enter(void *data, struct wl_keyboard *,
                      uint32_t serial, struct wl_surface *surface,
                      struct wl_array *)
{
    if (!surface) {
        // The surface this enter event corresponds to was already destroyed
        return;
    }

    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    conn->keyboard_enter_serial = serial;
    {
        /* The clipboard follows keyboard focus: the selection and the serial
         * it must quote belong to whichever client the host focused. */
        std::scoped_lock lock(display->windowsMutex);
        display->focus_task = conn->is_ctl ? std::nullopt
                                           : std::optional<uint32_t>(conn->task_id);
    }

    /* Keyboard focus is engagement too; cure a stale screen_on belief here
     * as well (greeter unlock re-enters without any ACTIVATED edge). Wake
     * before focusing so the resume isn't swallowed by sleep. */
    force_screen_wakeup(display);

    /* Reconcile the same way a click or a touch does, rather than asserting
     * unconditionally: with a session per task, every card switch is a
     * keyboard leave/enter pair, and each one was a binder round trip even
     * when Android already had that task focused. */
    reassert_task_focus(conn, surface, "keyboard enter");
}

static void
keyboard_handle_leave(void *data, struct wl_keyboard *,
                      uint32_t, struct wl_surface *)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;

    {
        std::scoped_lock lock(display->windowsMutex);
        if (!conn->is_ctl && display->focus_task == conn->task_id)
            display->focus_task.reset();
    }
    /* Their releases go to whichever surface has the keyboard next. */
    conn->metaDown = false;
    conn->hostShortcutKeys.reset();

    for (size_t i = 0; i < display->keysDown.size(); i++) {
        if (display->keysDown[i] == WL_KEYBOARD_KEY_STATE_PRESSED) {
            send_key_event(display, i, WL_KEYBOARD_KEY_STATE_RELEASED);
        }
    }
}

static void
keyboard_handle_key(void *data, struct wl_keyboard *,
                    uint32_t, uint32_t, uint32_t key,
                    uint32_t state)
{
    if (key == KEY_POWER)
        return;
    struct wl_conn *conn = (struct wl_conn *)data;
    /* On a card the host is the window manager: its Super shortcuts must not
     * also drive Android's (Meta+Ctrl+Down moves the task into a desk). */
    if (!conn->is_ctl && key < KEY_CNT) {
        const bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
        if (key == KEY_LEFTMETA || key == KEY_RIGHTMETA) {
            conn->metaDown = pressed;
            return;
        }
        if (pressed && conn->metaDown) {
            conn->hostShortcutKeys.set(key);
            return;
        }
        if (!pressed && conn->hostShortcutKeys.test(key)) {
            conn->hostShortcutKeys.reset(key);
            return;
        }
    }
    /* The key belongs to the card the host keyboard is on, whatever Android
     * has focused. Set before writing it: the HAL call returns once the
     * dispatcher knows. */
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED && conn->dpy->task_input != nullptr)
        conn->dpy->task_input->setKeyTarget(conn->is_ctl ? 0 : conn->task_id);
    send_key_event(conn->dpy, key, (enum wl_keyboard_key_state)state);
}

static void
keyboard_handle_modifiers(void *, struct wl_keyboard *, uint32_t, uint32_t,
                          uint32_t, uint32_t, uint32_t)
{
}

static void
keyboard_handle_repeat_info(void *, struct wl_keyboard *,
                            int32_t, int32_t)
{
}

static const struct wl_keyboard_listener keyboard_listener = {
    keyboard_handle_keymap,
    keyboard_handle_enter,
    keyboard_handle_leave,
    keyboard_handle_key,
    keyboard_handle_modifiers,
    keyboard_handle_repeat_info,
};

static void gesture_swipe_begin(struct wl_conn* conn, uint32_t id);
static void gesture_swipe_update(struct wl_conn* conn, uint32_t axis, int value);
static void gesture_swipe_end(struct wl_conn* conn);

static void pointer_send_position(struct wl_conn *conn, wl_fixed_t sx, wl_fixed_t sy);

static void
pointer_handle_enter(void *data, struct wl_pointer *,
                     uint32_t serial, struct wl_surface *surface,
                     wl_fixed_t sx, wl_fixed_t sy)
{
    if (!surface) {
        // The surface this enter event corresponds to was already destroyed
        return;
    }

    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    conn->pointer_surface = surface;
    conn->pointer_enter_serial = serial;
    /* The cursor handler is ctl's: it draws on ctl's surfaces and answers with
     * ctl's serial, so a task connection's enter must not drive it. Android's
     * own cursor images are therefore not shown over a streamed card; the host
     * draws its own pointer there. It can also be null between a ctl
     * disconnect and hwc_set recreating it. */
    if (conn->is_ctl && display->cursor_handler)
        display->cursor_handler->on_cursor_enter(display);
    pointer_send_position(conn, sx, sy);
}

static void
pointer_handle_leave(void *data, struct wl_pointer *,
                     uint32_t, struct wl_surface *)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    conn->pointer_surface = NULL;
}

/* Report the pointer at surface-local sx,sy. Enter carries a position too: a
 * click that follows it with no motion in between must not land where the
 * pointer last moved on another surface. */
static void
pointer_send_position(struct wl_conn *conn, wl_fixed_t sx, wl_fixed_t sy)
{
    struct display *display = conn->dpy;
    struct input_event event[5];
    struct timespec rt;
    int x, y;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_POINTER))
        return;

    if (!conn->pointer_surface)
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }
    x = wl_fixed_to_int(sx);
    y = wl_fixed_to_int(sy);
    if (display->scale != 1) {
        x = int(x * display->scale);
        y = int(y * display->scale);
    }
    const struct layerFrame off = layer_offset(conn, conn->pointer_surface);
    x += off.x;
    y += off.y;

    ADD_EVENT(EV_ABS, ABS_X, x);
    ADD_EVENT(EV_ABS, ABS_Y, y);
    ADD_EVENT(EV_REL, REL_X, x - conn->ptrPrvX);
    ADD_EVENT(EV_REL, REL_Y, y - conn->ptrPrvY);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);
    conn->ptrPrvX = x;
    conn->ptrPrvY = y;

    res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
pointer_handle_motion(void *data, struct wl_pointer *,
                      uint32_t, wl_fixed_t sx, wl_fixed_t sy)
{
    pointer_send_position((struct wl_conn *)data, sx, sy);
}

void
handle_relative_motion(void *data, struct zwp_relative_pointer_v1*,
        uint32_t, uint32_t, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t, wl_fixed_t)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[3];
    struct timespec rt;
    unsigned int res, n = 0;


    if (ensure_pipe(display, INPUT_POINTER))
        return;

    conn->rel_acc_x += wl_fixed_to_double(dx);
    conn->rel_acc_y += wl_fixed_to_double(dy);

    if (abs(conn->rel_acc_x) < 1 && abs(conn->rel_acc_y) < 1)
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_REL, REL_X, (int)conn->rel_acc_x);
    ADD_EVENT(EV_REL, REL_Y, (int)conn->rel_acc_y);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    conn->rel_acc_x -= (int)conn->rel_acc_x;
    conn->rel_acc_y -= (int)conn->rel_acc_y;

    res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
pointer_handle_button(void *data, struct wl_pointer *,
                      uint32_t, uint32_t, uint32_t button,
                      uint32_t state)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_POINTER))
        return;

    if (!conn->pointer_surface)
        return;

    if (state == WL_POINTER_BUTTON_STATE_PRESSED)
        reassert_task_focus(conn, conn->pointer_surface, "click");

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }
    ADD_EVENT(EV_KEY, button, state);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
pointer_handle_axis(void *data, struct wl_pointer *,
                    uint32_t, uint32_t axis, wl_fixed_t value)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;
    int move;
    double fVal = wl_fixed_to_double(value) / 10.0f;
    double step = 1.0f;

    if (ensure_pipe(display, INPUT_POINTER))
        return;

    if (!conn->pointer_surface)
        return;

    if (!display->reverseScroll) {
        fVal = -fVal;
    }

    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
        conn->wheelAccumulatorY += fVal;
        if (std::abs(conn->wheelAccumulatorY) < step)
            return;
        move = (int)(conn->wheelAccumulatorY / step);
        conn->wheelAccumulatorY = conn->wheelEvtIsDiscrete ? 0 :
                                     std::fmod(conn->wheelAccumulatorY, step);
    } else {
        conn->wheelAccumulatorX += fVal;
        if (std::abs(conn->wheelAccumulatorX) < step)
            return;
        move = (int)(conn->wheelAccumulatorX / step);
        conn->wheelAccumulatorX = conn->wheelEvtIsDiscrete ? 0 :
                                     std::fmod(conn->wheelAccumulatorX, step);
    }

    if (conn->wheelEvtIsTouchpad) {
        gesture_swipe_update(conn, axis, move);
        return;
    }

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_REL, (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) ? REL_WHEEL : REL_HWHEEL, move);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
pointer_handle_axis_source(void *data, struct wl_pointer *, uint32_t source)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    conn->wheelEvtIsDiscrete = (source == WL_POINTER_AXIS_SOURCE_WHEEL);
    conn->wheelEvtIsTouchpad = (source == WL_POINTER_AXIS_SOURCE_FINGER);

    if (conn->wheelEvtIsTouchpad)
        gesture_swipe_begin(conn, conn->pointer_enter_serial);
}

static void
pointer_handle_axis_stop(void *data, struct wl_pointer *, uint32_t, uint32_t)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;

    if (conn->wheelEvtIsTouchpad)
        gesture_swipe_end(conn);
}

static void
pointer_handle_axis_discrete(void *, struct wl_pointer *, uint32_t, int32_t)
{
}

static void
pointer_handle_frame(void *, struct wl_pointer *)
{
}

static const struct wl_pointer_listener pointer_listener = {
    pointer_handle_enter,
    pointer_handle_leave,
    pointer_handle_motion,
    pointer_handle_button,
    pointer_handle_axis,
    pointer_handle_frame,
    pointer_handle_axis_source,
    pointer_handle_axis_stop,
    pointer_handle_axis_discrete,
};


/* Slots are a single Android resource, so the array stays global; only the
 * key is per connection. A free slot has no connection. */
static bool
empty_touch_id(const struct wl_conn *conn) {
    struct display *display = conn->dpy;
    std::scoped_lock lock(display->input_mutex);
    for (auto const &slot : display->touch_id) {
        if (slot.conn == conn)
            return false;
    }
    return true;
}

static int
get_touch_id(const struct wl_conn *conn, int id)
{
    struct display *display = conn->dpy;
    std::scoped_lock lock(display->input_mutex);
    for (int i = 0; i < MAX_TOUCHPOINTS; i++) {
        if (display->touch_id[i].conn == conn && display->touch_id[i].id == id)
            return i;
    }
    return -1;
}

static int
create_touch_id(const struct wl_conn *conn, int id) {
    int i = get_touch_id(conn, id);
    if (i != -1)
        return i;

    struct display *display = conn->dpy;
    std::scoped_lock lock(display->input_mutex);
    for (i = 0; i < MAX_TOUCHPOINTS; i++) {
        if (!display->touch_id[i].conn) {
            display->touch_id[i] = { conn, id };
            return i;
        }
    }

    return -1;
}

static int
flush_touch_id(const struct wl_conn *conn, int id)
{
    struct display *display = conn->dpy;
    std::scoped_lock lock(display->input_mutex);
    for (int i = 0; i < MAX_TOUCHPOINTS; i++) {
        if (display->touch_id[i].conn == conn && display->touch_id[i].id == id) {
            display->touch_id[i] = {};
            return i;
        }
    }
    return -1;
}

/* Drop this connection's slots without touching anyone else's. */
static void
clear_touch_ids(const struct wl_conn *conn)
{
    struct display *display = conn->dpy;
    std::scoped_lock lock(display->input_mutex);
    for (auto &slot : display->touch_id) {
        if (slot.conn == conn)
            slot = {};
    }
}

/* MotionEvent actions, see android/input.h */
static constexpr int32_t kActionDown = 0;
static constexpr int32_t kActionUp = 1;
static constexpr int32_t kActionMove = 2;
static constexpr int32_t kActionCancel = 3;
static constexpr int32_t kActionPointerDown = 5;
static constexpr int32_t kActionPointerUp = 6;
static constexpr int kActionPointerIndexShift = 8;

static void
touch_position(struct wl_conn *conn, struct wl_surface *surface, wl_fixed_t x_w, wl_fixed_t y_w,
               float *x, float *y)
{
    const struct layerFrame off = layer_offset(conn, surface);
    *x = static_cast<float>(wl_fixed_to_double(x_w) * conn->dpy->scale + off.x);
    *y = static_cast<float>(wl_fixed_to_double(y_w) * conn->dpy->scale + off.y);
}

/* A wl_touch timestamp (ms, CLOCK_MONOTONIC truncated to 32 bits) as
 * CLOCK_MONOTONIC ns. Touch can arrive in bursts, and stamping it on arrival
 * makes Android's resampling and fling velocity jump. */
static int64_t
wl_touch_time_ns(uint32_t time_ms)
{
    const int64_t now = systemTime(SYSTEM_TIME_MONOTONIC);
    const uint32_t age_ms = static_cast<uint32_t>(now / 1000000) - time_ms;
    if (age_ms > 1000)
        return now; /* not on our clock */
    return now - static_cast<int64_t>(age_ms) * 1000000;
}

static void
wl_touch_timespec(uint32_t time_ms, struct timespec *rt)
{
    const int64_t ns = wl_touch_time_ns(time_ms);
    rt->tv_sec = ns / 1000000000;
    rt->tv_nsec = ns % 1000000000;
}

/* Send the gesture's pointers to its task; false when nothing took it. */
static bool
send_task_touch(struct wl_conn *conn, int32_t action)
{
    auto &t = conn->task_touch;
    ::android::hardware::hidl_vec<::vendor::waydroid::task::V1_1::IWaydroidTask::TouchPoint>
        points(t.points.size());
    for (size_t i = 0; i < t.points.size(); i++)
        points[i] = t.points[i].second;
    auto ret = conn->dpy->task_input->injectTaskTouch(t.task, action, t.down_time,
                                                     t.event_time, points);
    return ret.isOk() && ret;
}

static void
flush_task_touch_motion(struct wl_conn *conn)
{
    if (conn->task_touch.moved) {
        conn->task_touch.moved = false;
        send_task_touch(conn, kActionMove);
    }
}

/* A touch on a task window goes to that task's own window, whatever Android
 * has in front. Returns false to use the shared touchscreen instead. */
static bool
task_touch_down(struct wl_conn *conn, struct wl_surface *surface, int32_t id,
                uint32_t time, wl_fixed_t x_w, wl_fixed_t y_w)
{
    struct display *display = conn->dpy;
    auto &t = conn->task_touch;
    if (display->task_input == nullptr || t.state == wl_conn::task_touch::PIPE) {
        t.pipe_points++;
        return false;
    }
    if (!pthread_equal(pthread_self(), conn->wayland_thread))
        return false;

    float x, y;
    touch_position(conn, surface, x_w, y_w, &x, &y);
    if (t.state == wl_conn::task_touch::IDLE) {
        uint32_t task = 0;
        {
            std::scoped_lock lock(display->windowsMutex);
            struct window *window = window_for_surface(conn, surface);
            if (window && window->taskID != "none" && window->taskID != "0")
                task = static_cast<uint32_t>(strtoul(window->taskID.c_str(), nullptr, 10));
        }
        if (!task) {
            t.state = wl_conn::task_touch::PIPE;
            t.pipe_points = 1;
            return false;
        }
        t.task = task;
        t.down_time = t.event_time = wl_touch_time_ns(time);
        t.moved = false;
        t.points = {{id, {.id = 0, .x = x, .y = y, .pressure = 1.0f}}};
        if (!send_task_touch(conn, kActionDown)) {
            t.points.clear();
            t.state = wl_conn::task_touch::PIPE;
            t.pipe_points = 1;
            return false;
        }
        t.state = wl_conn::task_touch::TASK;
        return true;
    }

    flush_task_touch_motion(conn);
    t.event_time = std::max(t.event_time, wl_touch_time_ns(time));
    int32_t pointer = 0;
    for (bool taken = true; taken; pointer += taken) {
        taken = false;
        for (const auto &p : t.points)
            taken |= p.second.id == pointer;
    }
    t.points.push_back({id, {.id = pointer, .x = x, .y = y, .pressure = 1.0f}});
    send_task_touch(conn, kActionPointerDown |
                    static_cast<int32_t>(t.points.size() - 1) << kActionPointerIndexShift);
    return true;
}

static void
touch_handle_down(void *data, struct wl_touch *,
          uint32_t, uint32_t time, struct wl_surface *surface,
          int32_t id, wl_fixed_t x_w, wl_fixed_t y_w)
{
    if (!surface) {
        // The surface this down event corresponds to was already destroyed
        return;
    }

    struct wl_conn *conn = (struct wl_conn *)data;
    /* Android disables the touchscreen while asleep: this tap is lost. */
    if (conn->dpy->dozing)
        ALOGW("wl-health: touch down on %s while Android dozes (screen_on=%d)",
              conn->is_ctl ? "ctl" : std::to_string(conn->task_id).c_str(), conn->dpy->screen_on);
    struct display *display = conn->dpy;
    struct input_event event[6];
    struct timespec rt;
    int x, y;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_TOUCH))
        return;

    /* Before the event, not after: a tap on a card whose task Android has
     * backgrounded must raise that task first, or the touch is delivered to
     * whatever is in front instead. */
    reassert_task_focus(conn, surface, "touch");

    conn->touch_surfaces[id] = surface;
    if (task_touch_down(conn, surface, id, time, x_w, y_w))
        return;

    int touch_id = create_touch_id(conn, id);

    /* The compositor's time, not ours: touch can arrive in bursts. */
    wl_touch_timespec(time, &rt);
    {
        float fx, fy;
        touch_position(conn, surface, x_w, y_w, &fx, &fy);
        x = static_cast<int>(lroundf(fx));
        y = static_cast<int>(lroundf(fy));
    }

    ADD_EVENT(EV_ABS, ABS_MT_SLOT, touch_id);
    ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, touch_id);
    ADD_EVENT(EV_ABS, ABS_MT_POSITION_X, x);
    ADD_EVENT(EV_ABS, ABS_MT_POSITION_Y, y);
    ADD_EVENT(EV_ABS, ABS_MT_PRESSURE, 50);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
touch_handle_up(void *data, struct wl_touch *,
        uint32_t, uint32_t time, int32_t id)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[3];
    struct timespec rt;
    unsigned int res, n = 0;

    auto &t = conn->task_touch;
    if (t.state == wl_conn::task_touch::TASK) {
        flush_task_touch_motion(conn);
        t.event_time = std::max(t.event_time, wl_touch_time_ns(time));
        for (size_t i = 0; i < t.points.size(); i++) {
            if (t.points[i].first != id)
                continue;
            send_task_touch(conn, t.points.size() == 1 ? kActionUp
                            : kActionPointerUp | static_cast<int32_t>(i) << kActionPointerIndexShift);
            t.points.erase(t.points.begin() + i);
            break;
        }
        conn->touch_surfaces[id] = NULL;
        if (t.points.empty())
            t.state = wl_conn::task_touch::IDLE;
        return;
    }
    if (t.state == wl_conn::task_touch::PIPE && --t.pipe_points <= 0)
        t = {};

    int touch_id = flush_touch_id(conn, id);
    // Might not exist if we discarded the down event due to a NULL surface
    if (touch_id != -1) {
        if (ensure_pipe(display, INPUT_TOUCH))
            return;

        wl_touch_timespec(time, &rt);
        conn->touch_surfaces[id] = NULL;

        ADD_EVENT(EV_ABS, ABS_MT_SLOT, touch_id);
        ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, -1);
        ADD_EVENT(EV_SYN, SYN_REPORT, 0);

        res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
        if (res < sizeof(event))
            ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
    }
}

static void
touch_handle_motion(void *data, struct wl_touch *,
            uint32_t time, int32_t id, wl_fixed_t x_w, wl_fixed_t y_w)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[6];
    struct timespec rt;
    int x, y;
    unsigned int res, n = 0;

    auto &t = conn->task_touch;
    if (t.state == wl_conn::task_touch::TASK) {
        for (auto &p : t.points) {
            if (p.first != id)
                continue;
            auto ts = conn->touch_surfaces.find(id);
            touch_position(conn, ts == conn->touch_surfaces.end() ? nullptr : ts->second,
                           x_w, y_w, &p.second.x, &p.second.y);
            t.event_time = std::max(t.event_time, wl_touch_time_ns(time));
            t.moved = true;
        }
        return;
    }

    int touch_id = get_touch_id(conn, id);
    // Might not exist if we discarded the down event due to a NULL surface
    if (touch_id != -1) {
        if (ensure_pipe(display, INPUT_TOUCH))
            return;

        wl_touch_timespec(time, &rt);
        auto ts = conn->touch_surfaces.find(id);
        float fx, fy;
        touch_position(conn, ts == conn->touch_surfaces.end() ? nullptr : ts->second,
                       x_w, y_w, &fx, &fy);
        x = static_cast<int>(lroundf(fx));
        y = static_cast<int>(lroundf(fy));

        ADD_EVENT(EV_ABS, ABS_MT_SLOT, touch_id);
        ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, touch_id);
        ADD_EVENT(EV_ABS, ABS_MT_POSITION_X, x);
        ADD_EVENT(EV_ABS, ABS_MT_POSITION_Y, y);
        ADD_EVENT(EV_ABS, ABS_MT_PRESSURE, 50);
        ADD_EVENT(EV_SYN, SYN_REPORT, 0);

        res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
        if (res < sizeof(event))
            ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
    }
}

static void
touch_handle_frame(void *data, struct wl_touch *)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    if (conn->task_touch.state == wl_conn::task_touch::TASK)
        flush_task_touch_motion(conn);
}

static void
touch_handle_cancel(void *data, struct wl_touch *)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[6];
    struct timespec rt;
    unsigned int res, n;
    int i, id;

    if (conn->task_touch.state == wl_conn::task_touch::TASK) {
        send_task_touch(conn, kActionCancel);
        for (const auto &p : conn->task_touch.points)
            conn->touch_surfaces[p.first] = NULL;
    }
    conn->task_touch = {};

    if (ensure_pipe(display, INPUT_TOUCH))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }

    // Cancel this connection's touch points; other connections keep theirs.
    for (i = 0; i < MAX_TOUCHPOINTS; i++) {
        if (display->touch_id[i].conn == conn) {
            id = display->touch_id[i].id;
            {
                std::scoped_lock lock(display->input_mutex);
                display->touch_id[i] = {};
            }
            conn->touch_surfaces[id] = NULL;

            n = 0;
            // Turn finger into palm.
            ADD_EVENT(EV_ABS, ABS_MT_SLOT, i);
            ADD_EVENT(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM);
            ADD_EVENT(EV_SYN, SYN_REPORT, 0);
            // Lift off.
            ADD_EVENT(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER);
            ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, -1);
            ADD_EVENT(EV_SYN, SYN_REPORT, 0);

            res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
            if (res < sizeof(event))
                ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
        }
    }
}

static void
touch_handle_shape(void *data, struct wl_touch *, int32_t id, wl_fixed_t major, wl_fixed_t minor)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[5];
    struct timespec rt;
    unsigned int res, n = 0;

    int touch_id = get_touch_id(conn, id);
    // Might not exist if we discarded the down event due to a NULL surface
    if (touch_id != -1) {
        if (ensure_pipe(display, INPUT_TOUCH))
            return;

        if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
           ALOGE("%s:%d error in touch clock_gettime: %s",
                __FILE__, __LINE__, strerror(errno));
        }
        ADD_EVENT(EV_ABS, ABS_MT_SLOT, touch_id);
        ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, touch_id);
        ADD_EVENT(EV_ABS, ABS_MT_TOUCH_MAJOR, wl_fixed_to_int(major));
        ADD_EVENT(EV_ABS, ABS_MT_TOUCH_MINOR, wl_fixed_to_int(minor));
        ADD_EVENT(EV_SYN, SYN_REPORT, 0);

        res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
        if (res < sizeof(event))
            ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
    }
}

static void
touch_handle_orientation(void *, struct wl_touch *, int32_t, wl_fixed_t)
{
}

static const struct wl_touch_listener touch_listener = {
    touch_handle_down,
    touch_handle_up,
    touch_handle_motion,
    touch_handle_frame,
    touch_handle_cancel,
    touch_handle_shape,
    touch_handle_orientation,
};

static void
gesture_swipe_begin(struct wl_conn* conn, uint32_t id) {
    struct display *display = conn->dpy;
    // Do not interrupt active gestures
    if (!empty_touch_id(conn))
        return;

    conn->gesturePoints[0] = create_touch_id(conn, id);
    conn->gesturePosX = conn->ptrPrvX;
    conn->gesturePosY = conn->ptrPrvY;
    conn->gestureLength = -1;
}

static void
gesture_swipe_update(struct wl_conn* conn, uint32_t axis, int value) {
    struct display *display = conn->dpy;
    struct input_event event[12];
    struct timespec rt;
    unsigned int res, n = 0;

    if (conn->gesturePoints[0] == -1)
        return;

    if (ensure_pipe(display, INPUT_TOUCH))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    if (conn->gestureLength == -1) {
        ADD_EVENT(EV_ABS, ABS_MT_SLOT, conn->gesturePoints[0]);
        ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, conn->gesturePoints[0]);
        ADD_EVENT(EV_ABS, ABS_MT_POSITION_X, conn->gesturePosX);
        ADD_EVENT(EV_ABS, ABS_MT_POSITION_Y, conn->gesturePosY);
        ADD_EVENT(EV_ABS, ABS_MT_PRESSURE, 50);
        ADD_EVENT(EV_SYN, SYN_REPORT, 0);
    }

    conn->gestureLength = display->scrollSensitivity * display->scale * value;
    if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
        conn->gesturePosX += conn->gestureLength;
    } else {
        conn->gesturePosY += conn->gestureLength;
    }

    ADD_EVENT(EV_ABS, ABS_MT_SLOT, conn->gesturePoints[0]);
    ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, conn->gesturePoints[0]);
    ADD_EVENT(EV_ABS, ABS_MT_POSITION_X, conn->gesturePosX);
    ADD_EVENT(EV_ABS, ABS_MT_POSITION_Y, conn->gesturePosY);
    ADD_EVENT(EV_ABS, ABS_MT_PRESSURE, 50);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TOUCH], &event, n * sizeof(input_event));
    if (res < n * sizeof(input_event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
gesture_swipe_end(struct wl_conn* conn) {
    struct display *display = conn->dpy;
    struct input_event event[3];
    struct timespec rt;
    unsigned int res, n = 0;

    if (conn->gesturePoints[0] == -1)
        return;

    if (ensure_pipe(display, INPUT_TOUCH))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_ABS, ABS_MT_SLOT, conn->gesturePoints[0]);
    ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, -1);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    flush_touch_id(conn, display->touch_id[conn->gesturePoints[0]].id);
    conn->gesturePoints[0] = -1;

    res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
gesture_pinch_begin(void *data, struct zwp_pointer_gesture_pinch_v1 *, uint32_t id, uint32_t, struct wl_surface *, uint32_t)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;

    // Do not interrupt active gestures
    if (!empty_touch_id(conn))
        return;

    conn->gesturePoints[0] = create_touch_id(conn, id);
    conn->gesturePoints[1] = create_touch_id(conn, id + 1);
    conn->gesturePosX = conn->ptrPrvX;
    conn->gesturePosY = conn->ptrPrvY;
    conn->gestureLength = -1;
}

static void
gesture_pinch_update(void *data, struct zwp_pointer_gesture_pinch_v1 *, uint32_t,
            wl_fixed_t, wl_fixed_t, wl_fixed_t scale, wl_fixed_t)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[11];
    struct timespec rt;
    double zoom_scale = wl_fixed_to_double(scale);
    unsigned int res, n = 0;

    if (conn->gesturePoints[0] == -1 || conn->gesturePoints[1] == -1)
        return;

    if (ensure_pipe(display, INPUT_TOUCH))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    if (conn->gestureLength == -1) {
        conn->gestureLength = display->zoomSensitivity * display->scale * ((zoom_scale < 1) ? 2 : 1);

        ADD_EVENT(EV_ABS, ABS_MT_SLOT, conn->gesturePoints[0]);
        ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, conn->gesturePoints[0]);
        ADD_EVENT(EV_ABS, ABS_MT_POSITION_X, conn->gesturePosX - (conn->gestureLength / 2));
        ADD_EVENT(EV_ABS, ABS_MT_POSITION_Y, conn->gesturePosY);
        ADD_EVENT(EV_ABS, ABS_MT_PRESSURE, 50);

        ADD_EVENT(EV_ABS, ABS_MT_SLOT, conn->gesturePoints[1]);
        ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, conn->gesturePoints[1]);
        ADD_EVENT(EV_ABS, ABS_MT_POSITION_X, conn->gesturePosX + (conn->gestureLength / 2));
        ADD_EVENT(EV_ABS, ABS_MT_POSITION_Y, conn->gesturePosY);
        ADD_EVENT(EV_ABS, ABS_MT_PRESSURE, 50);

        ADD_EVENT(EV_SYN, SYN_REPORT, 0);

        res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
        if (res < sizeof(event))
            ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));

        n = 0;
    }

    ADD_EVENT(EV_ABS, ABS_MT_SLOT, conn->gesturePoints[0]);
    ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, conn->gesturePoints[0]);
    ADD_EVENT(EV_ABS, ABS_MT_POSITION_X, conn->gesturePosX - (conn->gestureLength * zoom_scale / 2));
    ADD_EVENT(EV_ABS, ABS_MT_POSITION_Y, conn->gesturePosY);
    ADD_EVENT(EV_ABS, ABS_MT_PRESSURE, 50);

    ADD_EVENT(EV_ABS, ABS_MT_SLOT, conn->gesturePoints[1]);
    ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, conn->gesturePoints[1]);
    ADD_EVENT(EV_ABS, ABS_MT_POSITION_X, conn->gesturePosX + (conn->gestureLength * zoom_scale / 2));
    ADD_EVENT(EV_ABS, ABS_MT_POSITION_Y, conn->gesturePosY);
    ADD_EVENT(EV_ABS, ABS_MT_PRESSURE, 50);

    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
gesture_pinch_end(void *data, struct zwp_pointer_gesture_pinch_v1 *, uint32_t, uint32_t, int)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[6];
    struct timespec rt;
    int touch_id[2];
    unsigned int res, n = 0;

    if (conn->gesturePoints[0] == -1 || conn->gesturePoints[1] == -1)
        return;

    if (ensure_pipe(display, INPUT_TOUCH))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_ABS, ABS_MT_SLOT, conn->gesturePoints[0]);
    ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, -1);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    ADD_EVENT(EV_ABS, ABS_MT_SLOT, conn->gesturePoints[1]);
    ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, -1);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    flush_touch_id(conn, display->touch_id[conn->gesturePoints[0]].id);
    flush_touch_id(conn, display->touch_id[conn->gesturePoints[1]].id);
    conn->gesturePoints[0] = conn->gesturePoints[1] = -1;

    res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static const struct zwp_pointer_gesture_pinch_v1_listener pinch_listener = {
    gesture_pinch_begin,
    gesture_pinch_update,
    gesture_pinch_end,
};

static void
xdg_wm_base_ping(void *, struct xdg_wm_base *wm_base, uint32_t serial)
{
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener xdg_wm_base_listener = {
    xdg_wm_base_ping,
};

static void
seat_handle_capabilities(void *data, struct wl_seat *seat, uint32_t wl_caps)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *d = conn->dpy;
    enum wl_seat_capability caps = (enum wl_seat_capability) wl_caps;

    /* The FIFOs and the input preferences are set up once in create_display:
     * they are one Android device set, and unlinking a node here would pull
     * it out from under every other connection. */
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !conn->pointer) {
        conn->pointer = wl_seat_get_pointer(seat);
        ensure_input_pipe(INPUT_POINTER);
        conn->ptrPrvX = 0;
        conn->ptrPrvY = 0;
        conn->gesturePoints[0] = conn->gesturePoints[1] = -1;
        wl_pointer_add_listener(conn->pointer, &pointer_listener, conn);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && conn->pointer) {
        wl_pointer_destroy(conn->pointer);
        conn->pointer = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !conn->keyboard) {
        conn->keyboard = wl_seat_get_keyboard(seat);
        ensure_input_pipe(INPUT_KEYBOARD);
        wl_keyboard_add_listener(conn->keyboard, &keyboard_listener, conn);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && conn->keyboard) {
        wl_keyboard_destroy(conn->keyboard);
        conn->keyboard = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !conn->touch) {
        conn->touch = wl_seat_get_touch(seat);
        ensure_input_pipe(INPUT_TOUCH);
        clear_touch_ids(conn);
        wl_touch_set_user_data(conn->touch, conn);
        wl_touch_add_listener(conn->touch, &touch_listener, conn);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && conn->touch) {
        wl_touch_destroy(conn->touch);
        conn->touch = NULL;
    }

    if (conn->pointer_gestures && conn->pointer) {
        if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && !conn->touch) {
            ensure_input_pipe(INPUT_TOUCH);
            clear_touch_ids(conn);
        }

        conn->pointer_gesture_pinch = zwp_pointer_gestures_v1_get_pinch_gesture(conn->pointer_gestures, conn->pointer);
        zwp_pointer_gesture_pinch_v1_add_listener(conn->pointer_gesture_pinch, &pinch_listener, conn);
    }
}

static void
seat_handle_name(void *, struct wl_seat *, const char *)
{
}

static const struct wl_seat_listener seat_listener = {
    seat_handle_capabilities,
    seat_handle_name,
};

static void dmabuf_format(void *, struct zwp_linux_dmabuf_v1 *, uint32_t);
static void
dmabuf_modifiers(void *data, struct zwp_linux_dmabuf_v1 * dmabuf,
         uint32_t format, uint32_t modifier_hi, uint32_t modifier_lo)
{
    dmabuf_format(data, dmabuf, format);

    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *d = conn->dpy;
    uint64_t modifier = ((uint64_t)modifier_hi << 32) | modifier_lo;
    if (modifier == DRM_FORMAT_MOD_INVALID)
        return;

    std::stringstream prop_name_stream;
    std::stringstream prop_value_stream;
    prop_name_stream << "waydroid.modifiers." << std::hex << format << "." << std::dec << conn->modifiers[format].size();
    prop_value_stream << std::hex << modifier;
    std::string prop_name = prop_name_stream.str();
    std::string prop_value = prop_value_stream.str();
    property_set(prop_name.c_str(), prop_value.c_str());

    conn->modifiers[format].push_back(modifier);
}

static void
dmabuf_format(void *data, struct zwp_linux_dmabuf_v1 *, uint32_t format)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *d = conn->dpy;
    conn->formats.insert(format);
}

static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {
    dmabuf_format,
    dmabuf_modifiers
};

static void
output_handle_mode(void *data, struct wl_output *,
                   uint32_t, int32_t width, int32_t height,
                   int32_t refresh)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *d = conn->dpy;
    /* One Android display, so only ctl describes it. Every connection binds
     * wl_output and gets these events, and Lomiri sizes each card
     * differently. */
    if (!conn->is_ctl)
        return;
    d->refresh = std::max(d->refresh, refresh);

    // Fallback size
    // We can't do anything meaningful if there's more than one display, just pick one at random
    // Hopefully these won't need to be used
    // NOTICE: Actually, this is wrong when using scaling. We should probably use xdg_output instead.
    d->full_width = width;
    d->full_height = height;
}

static void
output_handle_geometry(void *, struct wl_output *,
               int32_t, int32_t,
               int32_t, int32_t,
               int32_t,
               const char *, const char *,
               int32_t)
{
}

static void
output_handle_done(void *, struct wl_output *)
{
}

static void
output_handle_scale(void *data, struct wl_output *,
            int32_t scale)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *d = conn->dpy;
    if (!conn->is_ctl || d->scale_is_fractional)
        return;
    d->scale = std::max((int)d->scale, scale);
}

static const struct wl_output_listener output_listener = {
    output_handle_geometry,
    output_handle_mode,
    output_handle_done,
    output_handle_scale,
};

static void
presentation_clock_id(void *, struct wp_presentation *,
              uint32_t clk_id)
{
    ALOGE("*** %s: clk_id %d CLOCK_MONOTONIC %d", __func__, clk_id, CLOCK_MONOTONIC);
}

static const struct wp_presentation_listener presentation_listener = {
    presentation_clock_id
};

static void tablet_seat_handle_add_tablet(void *, struct zwp_tablet_seat_v2 *,
                                          struct zwp_tablet_v2 *)
{
}

static void tablet_seat_handle_add_pad(void*, struct zwp_tablet_seat_v2 *,
                                       struct zwp_tablet_pad_v2 *)
{
}

static void
tablet_tool_receive_type(void *data, struct zwp_tablet_tool_v2 *tool,
                         uint32_t type)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    uint16_t evt_code;
    switch(type) {
        case ZWP_TABLET_TOOL_V2_TYPE_PEN:
            evt_code = BTN_TOOL_PEN;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_ERASER:
            evt_code = BTN_TOOL_RUBBER;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_BRUSH:
            evt_code = BTN_TOOL_BRUSH;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_PENCIL:
            evt_code = BTN_TOOL_PENCIL;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_AIRBRUSH:
            evt_code = BTN_TOOL_AIRBRUSH;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_FINGER:
            evt_code = BTN_TOOL_FINGER;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_MOUSE:
            evt_code = BTN_TOOL_MOUSE;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_LENS:
            evt_code = BTN_TOOL_LENS;
            break;
        default:
            evt_code = BTN_DIGI;
    }
    conn->tablet_tools_evt[tool] = evt_code;
}

static void
tablet_tool_receive_hardware_serial(void *, struct zwp_tablet_tool_v2 *,
                                    uint32_t, uint32_t)
{
}

static void
tablet_tool_receive_hardware_id_wacom(void *, struct zwp_tablet_tool_v2 *,
                                      uint32_t, uint32_t)
{
}

static void
tablet_tool_receive_capability(void *, struct zwp_tablet_tool_v2 *, uint32_t)
{
}

static void
tablet_tool_receive_done(void *, struct zwp_tablet_tool_v2 *)
{
}

static void
tablet_tool_receive_removed(void *, struct zwp_tablet_tool_v2 *)
{
}

static void
tablet_tool_proximity_in(void *data, struct zwp_tablet_tool_v2 *tool,
                         uint32_t, struct zwp_tablet_v2 *,
                         struct wl_surface *surface)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_TABLET))
        return;

    conn->tablet_surface = surface;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_KEY, conn->tablet_tools_evt[tool], 1);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_proximity_out(void *data, struct zwp_tablet_tool_v2 *tool)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_TABLET))
        return;

    conn->tablet_surface = NULL;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_KEY, conn->tablet_tools_evt[tool], 0);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_down(void *data, struct zwp_tablet_tool_v2 *, uint32_t)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_KEY, BTN_TOUCH, 1);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_up(void *data, struct zwp_tablet_tool_v2 *)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_KEY, BTN_TOUCH, 0);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_motion(void *data, struct zwp_tablet_tool_v2 *,
                   wl_fixed_t x_w, wl_fixed_t y_w)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[3];
    struct timespec rt;
    int x, y;
    unsigned int res, n = 0;

    if (conn->tablet_surface) {
        if (ensure_pipe(display, INPUT_TABLET))
            return;

        if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
            ALOGE("%s:%d error in touch clock_gettime: %s",
                  __FILE__, __LINE__, strerror(errno));
        }
        x = wl_fixed_to_int(x_w);
        y = wl_fixed_to_int(y_w);
        if (display->scale != 1) {
            x = int(x * display->scale);
            y = int(y * display->scale);
        }
        const struct layerFrame off = layer_offset(conn, conn->tablet_surface);
        x += off.x;
        y += off.y;

        ADD_EVENT(EV_ABS, ABS_X, x);
        ADD_EVENT(EV_ABS, ABS_Y, y);
        ADD_EVENT(EV_SYN, SYN_REPORT, 0);

        res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
        if (res < sizeof(event))
            ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
    }
}

static void
tablet_tool_pressure(void *data, struct zwp_tablet_tool_v2 *,
                     uint32_t pressure)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    // wayland value is 16 bits. android expects 8 bits max.
    pressure >>= 8;

    ADD_EVENT(EV_ABS, ABS_PRESSURE, pressure);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_distance(void *data, struct zwp_tablet_tool_v2 *,
                     uint32_t distance_raw)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_ABS, ABS_DISTANCE, distance_raw);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_tilt(void *data, struct zwp_tablet_tool_v2 *,
                 wl_fixed_t tilt_x, wl_fixed_t tilt_y)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[3];
    struct timespec rt;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_ABS, ABS_TILT_X, wl_fixed_to_int(tilt_x));
    ADD_EVENT(EV_ABS, ABS_TILT_Y, wl_fixed_to_int(tilt_y));
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_rotation(void *, struct zwp_tablet_tool_v2 *, wl_fixed_t)
{
}

static void
tablet_tool_slider(void *, struct zwp_tablet_tool_v2 *, int32_t)
{
}

static void
tablet_tool_wheel(void *, struct zwp_tablet_tool_v2 *, wl_fixed_t, int32_t)
{
}

static void
tablet_tool_button_state(void *data, struct zwp_tablet_tool_v2 *,
                         uint32_t, uint32_t button, uint32_t state)
{
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    ADD_EVENT(EV_KEY, button, state);
    ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_frame(void *, struct zwp_tablet_tool_v2 *, uint32_t)
{
}

static const struct zwp_tablet_tool_v2_listener tablet_tool_listener = {
    .type = tablet_tool_receive_type,
    .hardware_serial = tablet_tool_receive_hardware_serial,
    .hardware_id_wacom = tablet_tool_receive_hardware_id_wacom,
    .capability = tablet_tool_receive_capability,
    .done = tablet_tool_receive_done,
    .removed = tablet_tool_receive_removed,
    .proximity_in = tablet_tool_proximity_in,
    .proximity_out = tablet_tool_proximity_out,
    .down = tablet_tool_down,
    .up = tablet_tool_up,
    .motion = tablet_tool_motion,
    .pressure = tablet_tool_pressure,
    .distance = tablet_tool_distance,
    .tilt = tablet_tool_tilt,
    .rotation = tablet_tool_rotation,
    .slider = tablet_tool_slider,
    .wheel = tablet_tool_wheel,
    .button = tablet_tool_button_state,
    .frame = tablet_tool_frame
};

static void tablet_seat_handle_add_tool(void *data, struct zwp_tablet_seat_v2 *,
                            struct zwp_tablet_tool_v2 *tool)
{
    if (!tool) {
        return;
    }

    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *d = conn->dpy;
    conn->tablet_tools.push_back(tool);
    zwp_tablet_tool_v2_add_listener(tool, &tablet_tool_listener, conn);
    ALOGI("Added tablet tool");
}

static const struct zwp_tablet_seat_v2_listener tablet_seat_listener = {
    tablet_seat_handle_add_tablet,
    tablet_seat_handle_add_tool,
    tablet_seat_handle_add_pad
};

static void add_tablet_seat(struct wl_conn *conn) {
    ensure_input_pipe(INPUT_TABLET);
    conn->tablet_seat = zwp_tablet_manager_v2_get_tablet_seat(conn->tablet_manager, conn->seat);
    zwp_tablet_seat_v2_add_listener(conn->tablet_seat, &tablet_seat_listener, conn);
}

static void
registry_handle_global(void *data, struct wl_registry *registry,
               uint32_t id, const char *interface, uint32_t version)
{
    struct wl_conn *conn = (struct wl_conn *)data;

    if (strcmp(interface, "wl_compositor") == 0) {
        conn->compositor =
            (struct wl_compositor*)wl_registry_bind(registry,
                id, &wl_compositor_interface, std::min(version, 5U));
    } else if (strcmp(interface, "wl_subcompositor") == 0) {
        conn->subcompositor =
        (struct wl_subcompositor*)wl_registry_bind(registry,
                id, &wl_subcompositor_interface, 1);
    } else if (strcmp(interface, "xdg_wm_base") == 0) {
        conn->wm_base = (struct xdg_wm_base*)wl_registry_bind(registry,
                id, &xdg_wm_base_interface, std::min(version, 6U));
        conn->reports_suspended = version >= XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION;
        xdg_wm_base_add_listener(conn->wm_base, &xdg_wm_base_listener, conn);
    } else if(strcmp(interface, "wl_shell") == 0) {
        conn->shell = (struct wl_shell *)wl_registry_bind(
                registry, id, &wl_shell_interface, 1);
    } else if (strcmp(interface, "wl_seat") == 0) {
        conn->seat = (struct wl_seat*)wl_registry_bind(registry, id,
                &wl_seat_interface, std::min(version, (uint32_t)WL_POINTER_AXIS_SOURCE_SINCE_VERSION));
        wl_seat_add_listener(conn->seat, &seat_listener, conn);
        if (conn->tablet_manager && !conn->tablet_seat)
            add_tablet_seat(conn);
        if (conn->data_device_manager && !conn->data_device) {
            conn->data_device = wl_data_device_manager_get_data_device(conn->data_device_manager, conn->seat);
            clipboard_watch_conn(conn);
        }
    } else if (strcmp(interface, "wl_shm") == 0) {
		conn->shm = (struct wl_shm *)wl_registry_bind(registry, id,
                &wl_shm_interface, 1);
    } else if (strcmp(interface, "wl_output") == 0) {
        conn->output = (struct wl_output*)wl_registry_bind(registry, id,
                &wl_output_interface, std::min(version, 3U));
        wl_output_add_listener(conn->output, &output_listener, conn);
        wl_display_roundtrip(conn->display);
    } else if (strcmp(interface, "wp_presentation") == 0) {
        bool no_presentation = property_get_bool("persist.waydroid.no_presentation", false);
        if (!no_presentation) {
            conn->presentation = (struct wp_presentation*)wl_registry_bind(registry, id,
                    &wp_presentation_interface, 1);
            wp_presentation_add_listener(conn->presentation,
                    &presentation_listener, conn);
        }
    } else if (strcmp(interface, "wp_viewporter") == 0) {
        conn->viewporter = (struct wp_viewporter*)wl_registry_bind(registry, id,
                &wp_viewporter_interface, 1);
    } else if ((conn->dpy->gtype == GrallocType::GRALLOC_ANDROID) &&
               (strcmp(interface, "android_wlegl") == 0)) {
        conn->android_wlegl = (struct android_wlegl*)wl_registry_bind(registry, id,
                &android_wlegl_interface, 1);
    } else if ((conn->dpy->gtype == GrallocType::GRALLOC_GBM || conn->dpy->gtype == GrallocType::GRALLOC_CROS) &&
               (strcmp(interface, "zwp_linux_dmabuf_v1") == 0)) {
        if (version < 3)
            return;
        conn->dmabuf = (struct zwp_linux_dmabuf_v1*)wl_registry_bind(registry, id,
                &zwp_linux_dmabuf_v1_interface, 3);
        zwp_linux_dmabuf_v1_add_listener(conn->dmabuf, &dmabuf_listener, conn);
    } else if (strcmp(interface, "zwp_tablet_manager_v2") == 0) {
        conn->tablet_manager = (struct zwp_tablet_manager_v2 *)wl_registry_bind(registry, id,
                &zwp_tablet_manager_v2_interface, 1);
        if (conn->tablet_manager && conn->seat)
            add_tablet_seat(conn);
    } else if (strcmp(interface, "zwp_pointer_constraints_v1") == 0) {
        conn->pointer_constraints = (struct zwp_pointer_constraints_v1 *)wl_registry_bind(
                registry, id, &zwp_pointer_constraints_v1_interface, 1);
    } else if (strcmp(interface, "zwp_pointer_gestures_v1") == 0) {
        conn->pointer_gestures = (struct zwp_pointer_gestures_v1 *)wl_registry_bind(
                registry, id, &zwp_pointer_gestures_v1_interface, 1);
    } else if (strcmp(interface, "zwp_relative_pointer_manager_v1") == 0) {
        conn->relative_pointer_manager = (struct zwp_relative_pointer_manager_v1 *)wl_registry_bind(
                registry, id, &zwp_relative_pointer_manager_v1_interface, 1);
    } else if (strcmp(interface, "zwp_idle_inhibit_manager_v1") == 0) {
        conn->idle_manager = (struct zwp_idle_inhibit_manager_v1 *)wl_registry_bind(
                registry, id, &zwp_idle_inhibit_manager_v1_interface, 1);
    } else if (strcmp(interface, "xdg_activation_v1") == 0) {
        conn->activation = (struct xdg_activation_v1 *)wl_registry_bind(
                registry, id, &xdg_activation_v1_interface, 1);
    } else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        conn->fractional_scale_manager = (struct wp_fractional_scale_manager_v1*)wl_registry_bind(registry, id,
                &wp_fractional_scale_manager_v1_interface, 1);
    } else if (strcmp(interface, wl_data_device_manager_interface.name) == 0) {
        conn->data_device_manager = (struct wl_data_device_manager *)wl_registry_bind(registry, id,
                &wl_data_device_manager_interface, std::min(version,  3U));
        if (conn->data_device_manager && conn->seat) {
            conn->data_device = wl_data_device_manager_get_data_device(conn->data_device_manager, conn->seat);
            clipboard_watch_conn(conn);
        }
    } else if (strcmp(interface, "gtk_shell1") == 0) {
        if (version < 6)
            conn->supports_cursor_viewport = false;
    } else if (strcmp(interface, "mir_shell_v1") == 0) {
        conn->supports_cursor_hw_buffer = false;
    }
}

static void
registry_handle_global_remove(void *, struct wl_registry *, uint32_t)
{
}

static const struct wl_registry_listener registry_listener = {
    registry_handle_global,
    registry_handle_global_remove
};

static int
str_starts_with(const char *a, const char *b)
{
    return strncmp(a, b, strlen(b));
}

GrallocType
get_gralloc_type(const char *gralloc)
{
    if (strcmp(gralloc, "default") == 0) {
        return GrallocType::GRALLOC_DEFAULT;
    } else if (strcmp(gralloc, "gbm") == 0) {
        return GrallocType::GRALLOC_GBM;
    } else if (str_starts_with(gralloc, "minigbm") == 0) {
        return GrallocType::GRALLOC_CROS;
    } else {
        return GrallocType::GRALLOC_ANDROID;
    }
}

static void
wayland_log_handler (const char *format, va_list args)
{
    LOG_PRI_VA (ANDROID_LOG_ERROR, "wayland-hwc", format, args);
}

bool display::task_closing(const std::string &tid) {
    std::scoped_lock lock(windowsMutex);
    auto it = tasks.find(tid);
    return it != tasks.end() && it->second.closing;
}

/* A close-pending task whose taskRemoved never arrived (lost oneway call,
 * removeTask failure) must not suppress its card forever. */
void display::expire_closing_marks() {
    std::scoped_lock lock(windowsMutex);
    auto now = std::chrono::steady_clock::now();
    for (auto &[tid, task] : tasks) {
        if (task.closing && now - task.closing_since > std::chrono::seconds(10)) {
            ALOGW("task %s: no taskRemoved within 10s of close, dropping close-pending mark", tid.c_str());
            task.closing = false;
        }
    }
}

/* Drop every trace of a task Android says is gone. Caller holds windowsMutex.
 * Returns whether a card was closed, so the caller can flush wayland once. */
bool display::forget_task(const std::string &tid) {
    tasks.erase(tid);
    task_cards.erase(tid);
    card_focus_tasks.erase(tid);
    for (auto it = task_cards.begin(); it != task_cards.end();) {
        if (it->second == tid) it = task_cards.erase(it);
        else ++it;
    }
    for (auto it = card_focus_tasks.begin(); it != card_focus_tasks.end();) {
        if (it->second == tid) it = card_focus_tasks.erase(it);
        else ++it;
    }

    /* task_streams is keyed by the numeric ID; entries self-healed from a
     * layer name are decimal too, but parse defensively. */
    char *end = nullptr;
    unsigned long id = strtoul(tid.c_str(), &end, 10);
    const bool numeric = end != tid.c_str() && *end == '\0';

    bool had_window = windows.find(tid) != windows.end();

    /* A task with a connection of its own takes its window and stream with
     * it: they hold that connection's proxies, so only the conn worker may
     * destroy them, and only after the dispatch thread is joined. */
    if (numeric && detach_task_conn(this, static_cast<uint32_t>(id)))
        return had_window;

    if (numeric)
        task_streams.erase(static_cast<uint32_t>(id));
    if (had_window)
        windows.erase(tid);
    return had_window;
}

window *open_windows::add(waydroid_hwc_composer_device_1 *pdev, const std::string& key, const std::string& aid, const std::string& tid, hwc_color_t color) {
    window *window = nullptr;
    update([&](){
        auto res = windows.emplace(
            key,
            window::create(pdev->display->ctl.get(), pdev->should_compose, aid, tid, color)
        );
        assert(res.second);
        window = res.first->second.get();
    });
    /* A new toplevel may need the display awake to draw its first frame; if it
     * launched while Android was dozed, wake it now (see any_window_visible). */
    update_screen_power(pdev->display);
    take_pending_raise(pdev->display, window);
    return window;
}

void open_windows::add(const std::string& key, std::unique_ptr<window> window) {
    struct display *display = window->conn->dpy;
    struct window *added = nullptr;
    update([&](){
        auto res = windows.emplace(
            key,
            std::move(window)
        );
        assert(res.second);
        added = res.first->second.get();
    });
    take_pending_raise(display, added);
}

void open_windows::clear_for_conn(const struct wl_conn *conn) {
    for (auto it = windows.begin(); it != windows.end();) {
        if (it->second->conn == conn)
            it = windows.erase(it);
        else
            ++it;
    }
    property_set("waydroid.open_windows", std::to_string(windows.size()).c_str());
    publish_open_apps();
}

void open_windows::clear() {
    windows.clear();
    property_set("waydroid.open_windows", "0");
    publish_open_apps();
}

/* Props outlive the composer but published_apps does not, so a card that was
 * open when the HAL died leaves waydroid.open.<appID>=1 with nothing left to
 * clear it: "waydroid app launch --wait" blocks forever, and the host launcher
 * therefore keeps treating the app as running, so its icon only re-focuses a
 * window that no longer exists. Call this before any window is created — every
 * such prop is stale by definition then, and publish_open_apps() re-sets the
 * ones that come back. */
void open_windows::clear_stale_props() {
    static const char kPrefix[] = "waydroid.open.";
    std::vector<std::string> stale;

    __system_property_foreach([](const prop_info *pi, void *cookie) {
        __system_property_read_callback(pi, [](void *cookie, const char *name,
                                               const char *value, uint32_t) {
            if (!strncmp(name, kPrefix, sizeof(kPrefix) - 1) && strcmp(value, "0"))
                static_cast<std::vector<std::string> *>(cookie)->emplace_back(name);
        }, cookie);
    }, &stale);

    for (auto const& name : stale) {
        ALOGI("clearing stale %s left by a previous composer instance", name.c_str());
        property_set(name.c_str(), "0");
    }
    property_set("waydroid.open_windows", "0");
}

/* Maintain waydroid.open.<appID> for "waydroid app launch --wait". */
void open_windows::publish_open_apps() {
    std::set<std::string> current;
    for (auto const& [key, win] : windows) {
        if (!win->appID.empty() && win->appID != "none")
            current.insert(win->appID);
    }
    for (auto const& aid : published_apps) {
        if (!current.count(aid))
            property_set(("waydroid.open." + aid).c_str(), "0");
    }
    for (auto const& aid : current) {
        if (!published_apps.count(aid))
            property_set(("waydroid.open." + aid).c_str(), "1");
    }
    published_apps = std::move(current);
}

void open_windows::erase(const_iterator pos) {
    struct display *display = pos->second->conn->dpy;
    update([&](){
        windows.erase(pos);
    });
    /* Destroying a surface emits no wl_output leave, so recheck visibility
     * here or the screen-power tracking stays "on" after the last window
     * closes. Not done in clear(): reconnect_display() tears down windows
     * only to recreate them, and must not flip the screen meanwhile. */
    update_screen_power(display);
}

std::unique_ptr<window> open_windows::extract(const key_type& key) {
    auto pos = windows.find(key);
    if (pos == windows.end())
        return nullptr;
    struct display *display = pos->second->conn->dpy;
    std::unique_ptr<window> win = std::move(pos->second);
    update([&](){
        windows.erase(pos);
    });
    /* See open_windows::erase: destroyed surfaces emit no output leave. */
    update_screen_power(display);
    return win;
}

void open_windows::erase(const key_type& key) {
    auto pos = windows.find(key);
    if (pos == windows.end())
        return;
    struct display *display = pos->second->conn->dpy;
    windows.erase(pos);
    std::string windows_size_str = std::to_string(windows.size());
    property_set("waydroid.open_windows", windows_size_str.c_str());
    publish_open_apps();
    update_screen_power(display);
}

/* Null every wayland global proxy pointer. The proxies themselves are freed by
 * wl_display_disconnect(); this just prevents stale use until they are rebound
 * by registry_handle_global() on the next roundtrip. */
static void reset_wayland_globals(struct wl_conn *conn) {
    conn->registry = nullptr;
    conn->compositor = nullptr;
    conn->subcompositor = nullptr;
    conn->seat = nullptr;
    conn->shell = nullptr;
    conn->shm = nullptr;
    conn->pointer = nullptr;
    conn->keyboard = nullptr;
    conn->touch = nullptr;
    conn->output = nullptr;
    conn->presentation = nullptr;
    conn->viewporter = nullptr;
    conn->android_wlegl = nullptr;
    conn->dmabuf = nullptr;
    conn->wm_base = nullptr;
    conn->tablet_manager = nullptr;
    conn->tablet_seat = nullptr;
    conn->pointer_constraints = nullptr;
    conn->pointer_gestures = nullptr;
    conn->pointer_gesture_pinch = nullptr;
    conn->relative_pointer_manager = nullptr;
    conn->relative_pointer = nullptr;
    conn->idle_manager = nullptr;
    conn->activation = nullptr;
    conn->fractional_scale_manager = nullptr;
    conn->data_device_manager = nullptr;
    conn->data_device = nullptr;
}

/* Tear down everything that belongs to the connection and reconnect,
 * rebinding globals. The caller has already dropped the display-side state
 * that references this connection's proxies. */
/* If the previous reconnect was moments ago, the new connection died right
 * away (e.g. a protocol error every frame). Back off so a reconnect loop
 * cannot saturate a core and drown the host compositor in connection churn.
 * Called before the caller drops its own state, so the sleep bounds the whole
 * cycle and not just the wayland half. */
static void wl_conn_reconnect_backoff(struct wl_conn *conn) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (conn->last_reconnect.tv_sec && now.tv_sec - conn->last_reconnect.tv_sec < 2) {
        ALOGE("wl_conn_reconnect: reconnecting again within 2s, backing off");
        usleep(500 * 1000);
    }
    conn->last_reconnect = now;
}

static void wl_conn_reconnect(struct wl_conn *conn) {
    conn->layers.clear();
    conn->touch_surfaces.clear();
    conn->task_touch = {};
    conn->tablet_tools.clear();
    conn->tablet_tools_evt.clear();
    conn->pointer_surface = nullptr;
    conn->tablet_surface = nullptr;
    /* Cached wl_buffers are keyed by gralloc handle, which Android reuses
     * across the reconnect: a stale hit would attach a freed proxy. */
    conn->buffer_map.clear();
    conn->formats.clear();
    conn->modifiers.clear();

    if (conn->registry)
        wl_registry_destroy(conn->registry);
    conn->proxies_valid = false;
    wl_display_disconnect(conn->display);
    conn->display = nullptr;
    reset_wayland_globals(conn);

    /* Reconnect with backoff; the host compositor may not be ready yet. */
    while (true) {
        conn->display = wl_display_connect(NULL);
        if (conn->display) {
            conn->proxies_valid = true;
            break;
        }
        ALOGE("wl_conn_reconnect: wl_display_connect failed, retrying");
        usleep(500 * 1000);
    }

    conn->registry = wl_display_get_registry(conn->display);
    wl_registry_add_listener(conn->registry, &registry_listener, conn);
    wl_display_roundtrip(conn->display);
    ALOGI("wl_conn_reconnect: rebound wayland globals on new connection");
}

void reconnect_display(struct display *display) {
    wl_conn_reconnect_backoff(display->ctl.get());

    /* Caller holds windowsMutex. Drop everything that references the dead
     * connection's proxies BEFORE wl_display_disconnect() frees them -- and
     * only that: a task connection is independent of ctl and keeps running. */
    display->windows.clear_for_conn(display->ctl.get());
    for (auto it = display->task_streams.begin(); it != display->task_streams.end();) {
        /* A stream whose task has its own connection imported its buffers
         * there; ctl's disconnect does not touch them. */
        if (display->task_conns.count(it->first))
            ++it;
        else
            it = display->task_streams.erase(it);
    }
    /* The cursor handler holds wl_surfaces; drop it now and let the caller
     * (which has pdev) recreate it after we rebind the compositor. */
    display->cursor_handler.reset();

    wl_conn_reconnect(display->ctl.get());
}

static void* wl_conn_thread(void* data) {
    auto* conn = static_cast<struct wl_conn *>(data);

    setpriority(PRIO_PROCESS, 0, HAL_PRIORITY_URGENT_DISPLAY);

    while (true) {
        if (wl_display_dispatch(conn->display) != -1) {
            conn->health_last_event_ns = systemTime(SYSTEM_TIME_MONOTONIC);
            continue;
        }

        conn->wl_alive = false;

        /* Torn down on purpose, or a task connection whose session is simply
         * gone: exit and let the joiner clean up. Only ctl is reconnected. */
        if (conn->stopping || !conn->is_ctl) {
            const int err = wl_display_get_error(conn->display);
            ALOGI("*** %s: task %u connection closed (stopping=%d err=%s); ending dispatch",
                  __PRETTY_FUNCTION__, conn->task_id, (bool)conn->stopping,
                  err ? strerror(err) : "-");
            return nullptr;
        }

        /* The connection dropped. Rather than aborting the whole HAL, signal
         * the compose thread to reconnect and park until it wakes us on the
         * fresh connection. */
        ALOGE("*** %s: Wayland client was disconnected: %s; awaiting reconnect",
              __PRETTY_FUNCTION__, strerror(errno));
        sem_wait(&conn->reconnect_resume);
        ALOGI("*** %s: resuming dispatch on reconnected display", __PRETTY_FUNCTION__);
    }
}

/* Connect to the host compositor, bind the globals and start dispatching.
 * Returns false with nothing left running on failure. */
static bool wl_conn_open(struct wl_conn *conn) {
    conn->supports_cursor_viewport = true;
    conn->supports_cursor_hw_buffer = property_get_bool("persist.waydroid.cursor_force_shm", false);
    sem_init(&conn->reconnect_resume, 0, 0);

    conn->display = wl_display_connect(NULL);
    ALOGI("WAYLAND_DISPLAY: %s", getenv("WAYLAND_DISPLAY"));
    ALOGI("XDG_RUNTIME_DIR: %s", getenv("XDG_RUNTIME_DIR"));
    if (!conn->display) {
        ALOGE("Couldn't open Wayland display.");
        sem_destroy(&conn->reconnect_resume);
        return false;
    }

    conn->registry = wl_display_get_registry(conn->display);
    wl_registry_add_listener(conn->registry, &registry_listener, conn);
    wl_display_roundtrip(conn->display);

    if (conn->dpy->gtype == GrallocType::GRALLOC_ANDROID && !conn->android_wlegl)
        ALOGE("GRALLOC_ANDROID requested, but the Wayland compositor did not advertise android_wlegl");

    if (pthread_create(&conn->wayland_thread, nullptr, wl_conn_thread, conn) != 0) {
        ALOGE("Couldn't create wayland thread");
        wl_display_disconnect(conn->display);
        sem_destroy(&conn->reconnect_resume);
        return false;
    }

    return true;
}

/* End the session host-side and make wl_display_dispatch return. This is what
 * xdg_toplevel_handle_close has always used to force a reconnect; it is also
 * the only way to wake the dispatch thread. pthread_kill(SIGTERM) does not:
 * nothing installs a handler, so the default disposition terminates the whole
 * composer, and the signal is process-wide however it is targeted. */
static void wl_conn_quiesce(struct wl_conn *conn) {
    conn->stopping = true;
    if (conn->display)
        shutdown(wl_display_get_fd(conn->display), SHUT_RDWR);
}

/* Stop dispatching. Separate from wl_conn_destroy so a caller can quiesce the
 * connection before tearing down state the dispatch thread can reach. */
static void wl_conn_stop(struct wl_conn *conn) {
    wl_conn_quiesce(conn);
    pthread_join(conn->wayland_thread, nullptr);
}

static void wl_conn_destroy(struct wl_conn *conn) {
    if (conn->wm_base)
        xdg_wm_base_destroy(conn->wm_base);

    if (conn->shell)
        wl_shell_destroy(conn->shell);

    if (conn->compositor)
        wl_compositor_destroy(conn->compositor);

    if (conn->tablet_manager) {
        for (struct zwp_tablet_tool_v2 *t : conn->tablet_tools) {
            zwp_tablet_tool_v2_destroy(t);
        }
        zwp_tablet_seat_v2_destroy(conn->tablet_seat);
        zwp_tablet_manager_v2_destroy(conn->tablet_manager);
    }

    if (conn->relative_pointer_manager)
        zwp_relative_pointer_manager_v1_destroy(conn->relative_pointer_manager);

    if (conn->pointer_constraints)
        zwp_pointer_constraints_v1_destroy(conn->pointer_constraints);

    wl_registry_destroy(conn->registry);
    wl_display_flush(conn->display);
    conn->proxies_valid = false;
    wl_display_disconnect(conn->display);

    sem_destroy(&conn->reconnect_resume);
}

/* Phase B of a task connection teardown: everything that blocks. The window
 * and the stream hold this connection's proxies, so they are destroyed first
 * and the connection itself last. Runs on the conn worker with no lock held. */
static void destroy_dying_conn(struct dying_task_conn &dying)
{
    if (dying.conn) {
        pthread_join(dying.conn->wayland_thread, nullptr);
        clear_touch_ids(dying.conn.get());
    }

    dying.win.reset();
    /* A slot the compositor still held is dropped here too: the socket is
     * already down, so its wl_buffer.release is never coming. */
    dying.stream.slots.clear();

    if (dying.conn) {
        dying.conn->buffer_map.clear();
        dying.conn->layers.clear();
        dying.conn->touch_surfaces.clear();
        dying.conn->tablet_tools.clear();
        dying.conn->tablet_tools_evt.clear();
        ALOGI("task %u: connection torn down", dying.conn->task_id);
        wl_conn_destroy(dying.conn.get());
        dying.conn.reset();
    }
}

static void open_task_conn(struct display *display, uint32_t taskId)
{
    auto conn = std::make_unique<wl_conn>();
    conn->dpy = display;
    conn->task_id = taskId;

    if (!wl_conn_open(conn.get())) {
        ALOGE("task %u: could not open a wayland connection", taskId);
        return;
    }

    {
        std::scoped_lock lock(display->windowsMutex);
        /* Connecting blocks on a roundtrip with no lock held, so the world can
         * move underneath us: the mode can end (leaving a live connection with
         * no toplevel that nothing would ever sweep) or the task can be
         * forgotten, which already ran its detach and found nothing. */
        const char *discard = nullptr;
        if (!display->task_streams_active)
            discard = "task streams ended while it was connecting";
        else if (display->task_cards.count(std::to_string(taskId)))
            discard = "the task was folded into another card";
        else if (display->task_conns.count(taskId))
            discard = "another connection won the race";
        else {
            auto task = display->tasks.find(std::to_string(taskId));
            if (task == display->tasks.end() || task->second.closing)
                discard = "the task went away while it was connecting";
        }

        if (!discard) {
            display->task_conns[taskId] = std::move(conn);
            ALOGI("task %u: wayland connection open", taskId);
            /* update_task_list withheld this task while the connection was
             * coming up, so SurfaceFlinger rendered nothing for it -- and it
             * only asks again when it composites. Nothing else is going to
             * change on screen, so ask for the frame that lets it through.
             * Through want_frame: invalidate takes the adapter mutex, which a
             * presenting hwc_set already holds while it waits for
             * windowsMutex -- calling it here would deadlock both. */
            display->want_frame.store(true);
            return;
        }
        ALOGI("task %u: dropping the connection just opened, %s", taskId, discard);
    }

    struct dying_task_conn spare;
    wl_conn_quiesce(conn.get());
    spare.conn = std::move(conn);
    destroy_dying_conn(spare);
}

static void conn_worker(struct display *display)
{
    std::unique_lock<std::mutex> lock(display->conn_worker_mutex);
    /* Quitting must drain, not abandon: what is left in the graveyard still
     * owns dispatch threads and proxies. No new connection is opened once
     * quit is set. */
    while (!display->conn_worker_quit || !display->conn_graveyard.empty()) {
        if (display->conn_graveyard.empty() && display->conn_open_requests.empty()) {
            display->conn_worker_cond.wait(lock);
            continue;
        }

        /* Reap before opening: a task whose card was just closed and
         * relaunched must not hold two connections at once. */
        if (!display->conn_graveyard.empty()) {
            std::vector<dying_task_conn> dead;
            dead.swap(display->conn_graveyard);
            lock.unlock();
            for (auto &dying : dead)
                destroy_dying_conn(dying);
            dead.clear();
            lock.lock();
            continue;
        }

        const uint32_t taskId = *display->conn_open_requests.begin();
        display->conn_open_requests.erase(display->conn_open_requests.begin());
        display->conn_opens_in_flight.insert(taskId);
        lock.unlock();
        open_task_conn(display, taskId);
        lock.lock();
        display->conn_opens_in_flight.erase(taskId);
    }
}

void request_task_conn(struct display *display, uint32_t taskId)
{
    {
        std::scoped_lock lock(display->conn_worker_mutex);
        if (display->conn_opens_in_flight.count(taskId))
            return;
        if (!display->conn_open_requests.insert(taskId).second)
            return;
    }
    display->conn_worker_cond.notify_one();
}

/* Phase A for every task connection at once: the tables are emptied here and
 * the worker destroys what was in them. Non-blocking, so it is safe on the
 * compose thread. */
void drop_all_task_conns(struct display *display)
{
    std::scoped_lock lock(display->windowsMutex);

    std::vector<uint32_t> tasks;
    for (auto const& [taskId, conn] : display->task_conns) {
        (void)conn;
        tasks.push_back(taskId);
    }
    for (uint32_t taskId : tasks)
        detach_task_conn(display, taskId);

    /* Streams of tasks that never got a connection of their own are still
     * here -- and in the multiplexed build that is all of them, holding ctl
     * wl_buffers plus busy slots whose release will never come. A stale busy
     * slot refuses the next post for it with -EBUSY, which is what earns
     * SurfaceFlinger's 300-frame backoff. */
    display->task_streams.clear();

    std::scoped_lock requests(display->conn_worker_mutex);
    display->conn_open_requests.clear();
}

bool detach_task_conn(struct display *display, uint32_t taskId)
{
    auto it = display->task_conns.find(taskId);
    if (it == display->task_conns.end())
        return false;

    struct dying_task_conn dying;
    /* Phase A. End the session host-side first: the dispatch thread then
     * unwinds on its own while we take the window and the stream out of
     * reach. Both stay alive until the worker destroys them, so a handler
     * still blocked on windowsMutex cannot find a freed window. */
    wl_conn_quiesce(it->second.get());
    dying.conn = std::move(it->second);
    display->task_conns.erase(it);

    if (display->focus_task == taskId)
        display->focus_task.reset();

    dying.win = display->windows.extract(std::to_string(taskId));

    auto stream = display->task_streams.find(taskId);
    if (stream != display->task_streams.end()) {
        dying.stream = std::move(stream->second);
        display->task_streams.erase(stream);
    }

    {
        std::scoped_lock lock(display->conn_worker_mutex);
        display->conn_open_requests.erase(taskId);
        display->conn_graveyard.push_back(std::move(dying));
        /* An open still in flight for this task is now stale; open_task_conn
         * discards it because the task is gone or the mode ended. */
    }
    display->conn_worker_cond.notify_one();
    return true;
}

struct display *
create_display(const char *gralloc)
{
    struct display *display = new struct display();
    if (display == NULL) {
        ALOGE("out of memory");
        return NULL;
    }
    wl_log_set_handler_client(wayland_log_handler);
    display->system_version = property_get_int32("ro.system.build.version.sdk", 0);
    display->gtype = get_gralloc_type(gralloc);
    display->refresh = 0;
    display->isMaximized = true;

    sem_init(&display->egl_go, 0, 0);
    sem_init(&display->egl_done, 0, 0);

    umask(0);
    mkdir("/dev/input", S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH);
    chown("/dev/input", 1000, 1000);
    init_input_devices(display);

    display->ctl = std::make_unique<wl_conn>();
    display->ctl->dpy = display;
    display->ctl->is_ctl = true;
    if (!wl_conn_open(display->ctl.get())) {
        sem_destroy(&display->egl_go);
        sem_destroy(&display->egl_done);
        return nullptr;
    }

    display->task = IWaydroidTask::getService();
    if (display->task != nullptr && property_get_bool("persist.waydroid.targeted_input", true))
        display->task_input = ::vendor::waydroid::task::V1_1::IWaydroidTask::castFrom(display->task);
    display->deactivate_thread = std::thread(deactivate_worker, display);
    display->resize_thread = std::thread(resize_worker, display);
    display->area_thread = std::thread(area_worker, display);
    start_wl_health(display);
    display->conn_worker_thread = std::thread(conn_worker, display);
    return display;
}

void
destroy_display(struct display *display)
{
    /* It samples ctl->display, which wl_conn_stop frees. */
    stop_wl_health(display);
    wl_conn_stop(display->ctl.get());

    /* Every task connection has its own dispatch thread running on its own
     * proxies; hand them to the worker before it is joined below. */
    drop_all_task_conns(display);

    if (display->deactivate_thread.joinable()) {
        {
            std::scoped_lock lock(display->deactivate_mutex);
            display->deactivate_quit = true;
            display->deactivate_cond.notify_one();
        }
        display->deactivate_thread.join();
    }

    if (display->resize_thread.joinable()) {
        {
            std::scoped_lock lock(display->resize_mutex);
            display->resize_quit = true;
            display->resize_cond.notify_one();
        }
        display->resize_thread.join();
    }

    if (display->area_thread.joinable()) {
        {
            std::scoped_lock lock(display->area_mutex);
            display->area_quit = true;
            display->area_cond.notify_one();
        }
        display->area_thread.join();
    }

    if (display->conn_worker_thread.joinable()) {
        {
            std::scoped_lock lock(display->conn_worker_mutex);
            display->conn_worker_quit = true;
            display->conn_worker_cond.notify_one();
        }
        display->conn_worker_thread.join();
    }

    /* ~window ends in wl_display_flush(conn->display) and every cached buffer
     * frees a wl_buffer, so both must go while ctl is still connected. */
    display->windows.clear();
    display->task_streams.clear();

    wl_conn_destroy(display->ctl.get());

    delete display;
}
