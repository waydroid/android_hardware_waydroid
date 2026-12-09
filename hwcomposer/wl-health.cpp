/*
 * Wayland connection health, logged under "wl-health" in the hwcomposer tag.
 *
 * Once a second, for ctl and every task connection: bytes the host has not
 * read yet (SIOCOUTQ), how long ago the host last sent anything, the fatal
 * error libwayland latched, and what this side wrote. Quiet while healthy;
 * a backlog or an error logs every connection, so the next incident shows
 * which side stopped. A one-line summary per minute gives the baseline.
 */

#define LOG_TAG "hwcomposer"

#include <linux/sockios.h>
#include <sys/ioctl.h>

#include <log/log.h>
#include <utils/Timers.h>

#include "wayland-hwc.h"

namespace {

constexpr int kBacklogWarn = 16 * 1024;
constexpr int kBacklogClear = 4 * 1024;
constexpr int kSummaryEverySamples = 60;

struct conn_sample {
    int outq = -1;
    int err = 0;
    double event_age_s = -1;
    uint32_t present = 0, stream = 0, scene = 0;
};

struct conn_history {
    int last_outq = 0;
    bool backlogged = false;
    bool fatal_reported = false;
    uint64_t minute_commits = 0;
    int minute_max_outq = 0;
};

std::string conn_name(const wl_conn *conn)
{
    return conn->is_ctl ? std::string("ctl") : "task " + std::to_string(conn->task_id);
}

conn_sample sample(wl_conn *conn, nsecs_t now)
{
    conn_sample s;
    if (conn->display) {
        int outq = 0;
        if (ioctl(wl_display_get_fd(conn->display), SIOCOUTQ, &outq) == 0)
            s.outq = outq;
        s.err = wl_display_get_error(conn->display);
    }
    const int64_t last = conn->health_last_event_ns.load();
    if (last)
        s.event_age_s = (now - last) / 1e9;
    s.present = conn->health_present_commits.exchange(0);
    s.stream = conn->health_stream_posts.exchange(0);
    s.scene = conn->health_scene_posts.exchange(0);
    return s;
}

/* Windows on this connection, as "app act/susp/out". Caller holds windowsMutex. */
std::string windows_of(struct display *display, const wl_conn *conn)
{
    std::string out;
    for (auto const& [key, w] : display->windows) {
        (void)key;
        if (!w || w->conn != conn)
            continue;
        if (!out.empty())
            out += ' ';
        out += w->appID.empty() ? w->taskID : w->appID;
        out += " act=" + std::to_string(w->activated) + " susp=" + std::to_string(w->suspended) +
               " out=" + std::to_string(w->outputs_entered);
    }
    return out.empty() ? "-" : out;
}

void log_conn(int prio, struct display *display, wl_conn *conn, const conn_sample &s, int delta)
{
    LOG_PRI(prio, LOG_TAG,
            "wl-health: %s outq=%d (%+d/s) last_event=%.1fs err=%d(%s) wrote/s: present=%u "
            "stream=%u scene=%u | win: %s | screen_on=%d dozing=%d",
            conn_name(conn).c_str(), s.outq, delta, s.event_age_s, s.err,
            s.err ? strerror(s.err) : "-", s.present, s.stream, s.scene,
            windows_of(display, conn).c_str(), display->screen_on, display->dozing.load());
}

void health_loop(struct display *display)
{
    std::map<const wl_conn *, conn_history> history;
    nsecs_t lock_wait_since = 0;
    int samples = 0;

    std::unique_lock<std::mutex> wait(display->health_mutex);
    while (!display->health_quit) {
        display->health_cond.wait_for(wait, std::chrono::seconds(1));
        if (display->health_quit)
            break;
        wait.unlock();

        const nsecs_t now = systemTime(SYSTEM_TIME_MONOTONIC);
        /* Never block on windowsMutex: a stuck holder is itself worth logging. */
        bool locked = false;
        for (int i = 0; i < 10 && !(locked = display->windowsMutex.try_lock()); i++)
            usleep(20 * 1000);
        if (!locked) {
            if (!lock_wait_since)
                lock_wait_since = now;
            ALOGW("wl-health: windowsMutex unavailable for %.1fs", (now - lock_wait_since) / 1e9);
            wait.lock();
            continue;
        }
        if (lock_wait_since) {
            ALOGW("wl-health: windowsMutex free again after %.1fs", (now - lock_wait_since) / 1e9);
            lock_wait_since = 0;
        }

        std::vector<std::pair<wl_conn *, conn_sample>> conns;
        if (display->ctl)
            conns.emplace_back(display->ctl.get(), sample(display->ctl.get(), now));
        for (auto const& [taskId, conn] : display->task_conns) {
            (void)taskId;
            conns.emplace_back(conn.get(), sample(conn.get(), now));
        }

        bool alarm = false;
        for (auto &[conn, s] : conns) {
            auto &h = history[conn];
            if (s.err && !h.fatal_reported)
                alarm = true;
            if (s.outq >= kBacklogWarn)
                alarm = true;
            if (h.backlogged && s.outq >= 0 && s.outq < kBacklogClear)
                alarm = true; /* log the recovery too */
        }
        if (alarm) {
            for (auto &[conn, s] : conns) {
                auto &h = history[conn];
                const bool fatal_now = s.err && !h.fatal_reported;
                log_conn(fatal_now ? ANDROID_LOG_ERROR : ANDROID_LOG_WARN, display, conn, s,
                         s.outq - h.last_outq);
                if (fatal_now)
                    h.fatal_reported = true;
                if (s.outq >= kBacklogWarn)
                    h.backlogged = true;
                else if (s.outq < kBacklogClear)
                    h.backlogged = false;
            }
        }

        for (auto &[conn, s] : conns) {
            auto &h = history[conn];
            h.last_outq = s.outq;
            h.minute_commits += s.present + s.stream + s.scene;
            h.minute_max_outq = std::max(h.minute_max_outq, s.outq);
        }

        if (++samples >= kSummaryEverySamples) {
            samples = 0;
            std::string line;
            for (auto &[conn, s] : conns) {
                auto &h = history[conn];
                char part[160];
                snprintf(part, sizeof(part), "%s%s: %llu commits, max outq %d, last_event %.0fs",
                         line.empty() ? "" : "; ", conn_name(conn).c_str(),
                         (unsigned long long)h.minute_commits, h.minute_max_outq, s.event_age_s);
                line += part;
                h.minute_commits = 0;
                h.minute_max_outq = 0;
            }
            ALOGI("wl-health: last 60s: %s | screen_on=%d dozing=%d", line.c_str(),
                  display->screen_on, display->dozing.load());
        }

        /* Forget connections that are gone; a new one may reuse the address. */
        for (auto it = history.begin(); it != history.end();) {
            bool live = false;
            for (auto &[conn, s] : conns)
                live |= conn == it->first;
            it = live ? std::next(it) : history.erase(it);
        }

        display->windowsMutex.unlock();
        wait.lock();
    }
}

} // namespace

void start_wl_health(struct display *display)
{
    display->health_thread = std::thread(health_loop, display);
}

void stop_wl_health(struct display *display)
{
    if (!display->health_thread.joinable())
        return;
    {
        std::lock_guard<std::mutex> lock(display->health_mutex);
        display->health_quit = true;
    }
    display->health_cond.notify_one();
    display->health_thread.join();
}
