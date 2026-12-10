/*
 * Copyright (C) 2025 The Waydroid Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Thank you @emersion:
 * https://emersion.fr/blog/2020/wayland-clipboard-drag-and-drop/
 */

#include "WaydroidClipboard.h"

#include <log/log.h>
#include <utils/Timers.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <algorithm>
#include <thread>
#include <vector>

#include <wayland-client.h>

static const std::vector<std::string> MIME_TYPES = {
    "text/plain;charset=utf-8",
    "UTF8_STRING",
    "text/plain",
    "TEXT",
    "STRING",
};

static void data_source_handle_send(void *data, struct wl_data_source *, const char *mime_type, int fd) {
    // An application wants to paste the clipboard contents
    const char *text = (const char *)data;
    if (std::find(MIME_TYPES.begin(), MIME_TYPES.end(), mime_type) != MIME_TYPES.end()) {
        for (size_t left = strlen(text); left > 0;) {
            ssize_t n = write(fd, text, left);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                ALOGW("Paste target stopped reading: %s", strerror(errno));
                break;
            }
            text += n;
            left -= n;
        }
    } else
        ALOGE("Destination client requested unsupported MIME type: %s", mime_type);
    close(fd);
}

static void data_source_handle_cancelled(void *data, struct wl_data_source *source) {
    // An application has replaced the clipboard contents
    wl_data_source_destroy(source);
    free(data);
}

static void data_source_handle_target(void *, struct wl_data_source *, const char *) {}
static void data_source_handle_dnd_drop_performed(void *, struct wl_data_source *) {}
static void data_source_handle_dnd_finished(void *, struct wl_data_source *) {}
static void data_source_handle_action(void *, struct wl_data_source *, uint32_t) {}

static const struct wl_data_source_listener data_source_listener = {
    .target = data_source_handle_target,
    .send = data_source_handle_send,
    .cancelled = data_source_handle_cancelled,
    .dnd_drop_performed = data_source_handle_dnd_drop_performed,
    .dnd_finished =data_source_handle_dnd_finished,
    .action = data_source_handle_action,
};

/* How long a source gets to hand over its data. */
static constexpr int SELECTION_READ_TIMEOUT_MS = 2000;

static void read_selection(struct wl_conn *conn, struct wl_data_offer *offer, const std::string &mime_type) {
    struct display *display = conn->dpy;
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) {
        wl_data_offer_destroy(offer);
        return;
    }
    wl_data_offer_receive(offer, mime_type.c_str(), fds[1]);
    close(fds[1]);
    wl_data_offer_destroy(offer);
    wl_display_flush(conn->display);

    uint64_t gen;
    {
        std::scoped_lock lock(display->clipboard_mutex);
        gen = ++display->clipboard_gen;
    }

    /* Read off the dispatch thread. The source is often another of our own
     * connections, and its send event needs that connection's dispatch
     * thread; blocking here deadlocked them and starved input. */
    std::thread([display, fd = fds[0], gen] {
        std::string contents;
        const int64_t deadline = systemTime(SYSTEM_TIME_MONOTONIC) +
                                 milliseconds_to_nanoseconds(SELECTION_READ_TIMEOUT_MS);
        while (true) {
            const int64_t left_ms = nanoseconds_to_milliseconds(deadline - systemTime(SYSTEM_TIME_MONOTONIC));
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            if (left_ms <= 0 || poll(&pfd, 1, (int)left_ms) <= 0) {
                ALOGW("Clipboard source did not finish within %d ms", SELECTION_READ_TIMEOUT_MS);
                break;
            }
            char buf[1024];
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            contents.append(buf, n);
        }
        close(fd);

        // Keep what we have if the host handed us nothing, so a failed handshake
        // doesn't wipe a clip an Android app just set. A newer offer wins.
        std::scoped_lock lock(display->clipboard_mutex);
        if (!contents.empty() && gen == display->clipboard_gen)
            display->clipboard = std::move(contents);
    }).detach();
}

static void data_device_handle_selection(void *data, struct wl_data_device *, struct wl_data_offer *offer) {
    // An application has set the clipboard contents
    struct wl_conn *conn = (struct wl_conn *)data;
    if (offer == NULL) {
        conn->clipboard_offer_mime_types.clear();
        return;
    }

    std::string mime_type;
    for (auto mime_type_req : MIME_TYPES) {
        if (std::find(conn->clipboard_offer_mime_types.begin(), conn->clipboard_offer_mime_types.end(), mime_type_req) != conn->clipboard_offer_mime_types.end()) {
            mime_type = mime_type_req;
            break;
        }
    }
    conn->clipboard_offer_mime_types.clear();

    if (mime_type.empty()) {
        // No supported mime-type
        wl_data_offer_destroy(offer);
        return;
    }

    read_selection(conn, offer, mime_type);
}

static void data_offer_handle_source_actions(void *, struct wl_data_offer *, uint32_t) {}
static void data_offer_handle_action(void *, struct wl_data_offer *, uint32_t) {}

static void data_offer_handle_offer(void *data, struct wl_data_offer *, const char *mime_type) {
    struct wl_conn *conn = (struct wl_conn *)data;
    conn->clipboard_offer_mime_types.push_back(mime_type);
}

static const struct wl_data_offer_listener data_offer_listener = {
    .offer = data_offer_handle_offer,
    .source_actions = data_offer_handle_source_actions,
    .action = data_offer_handle_action,
};

static void data_device_handle_data_offer(void *data, struct wl_data_device *, struct wl_data_offer *offer) {
    if (!offer) {
        return;
    }
    // An application has created a new data source
    struct wl_conn *conn = (struct wl_conn *)data;
    struct display *display = conn->dpy;
    wl_data_offer_add_listener(offer, &data_offer_listener, conn);
}

static void data_device_handle_enter(void *, struct wl_data_device *, uint32_t, struct wl_surface *, wl_fixed_t, wl_fixed_t, struct wl_data_offer *) {}
static void data_device_handle_leave(void *, struct wl_data_device *) {}
static void data_device_handle_motion(void *, struct wl_data_device *, uint32_t, wl_fixed_t, wl_fixed_t) {}
static void data_device_handle_drop(void *, struct wl_data_device *) {}

static const struct wl_data_device_listener data_device_listener = {
    .data_offer = data_device_handle_data_offer,
    .enter = data_device_handle_enter,
    .leave = data_device_handle_leave,
    .motion = data_device_handle_motion,
    .drop = data_device_handle_drop,
    .selection = data_device_handle_selection,
};

void clipboard_watch_conn(struct wl_conn *conn)
{
    if (conn->data_device)
        wl_data_device_add_listener(conn->data_device, &data_device_listener, conn);
}

/* The connection holding host keyboard focus, whose data device carries the
 * selection and whose serial set_selection must quote. Caller holds
 * windowsMutex. */
static struct wl_conn *clipboard_conn(struct display *display)
{
    if (display->focus_task) {
        auto it = display->task_conns.find(*display->focus_task);
        if (it != display->task_conns.end() && it->second->wl_alive)
            return it->second.get();
    }
    return display->ctl.get();
}

namespace vendor::waydroid::clipboard::implementation {

WaydroidClipboard::WaydroidClipboard(struct display* display)
    : mDisplay(display)
{
    clipboard_watch_conn(mDisplay->ctl.get());
}

// Methods from ::vendor::waydroid::clipboard::V1_0::IWaydroidClipboard follow.
Return<void> WaydroidClipboard::sendClipboardData(const hidl_string& in) {
    {
        std::scoped_lock lock(mDisplay->clipboard_mutex);
        mDisplay->clipboard = in;
        ++mDisplay->clipboard_gen;
    }

    std::scoped_lock lock(mDisplay->windowsMutex);
    struct wl_conn *conn = clipboard_conn(mDisplay);
    if (!conn->data_device)
        return Void();

    struct wl_data_source *source = wl_data_device_manager_create_data_source(conn->data_device_manager);
    wl_data_source_add_listener(source, &data_source_listener, strdup(in.c_str()));
    for (auto mime_type : MIME_TYPES)
        wl_data_source_offer(source, mime_type.c_str());
    wl_data_device_set_selection(conn->data_device, source, conn->keyboard_enter_serial);
    wl_display_flush(conn->display);

    return Void();
}

Return<void> WaydroidClipboard::getClipboardData(getClipboardData_cb out_cb) {
    std::string clip;
    {
        std::scoped_lock lock(mDisplay->clipboard_mutex);
        clip = mDisplay->clipboard;
    }
    out_cb(clip);
    return Void();
}

}  // namespace vendor::waydroid::clipboard::implementation
