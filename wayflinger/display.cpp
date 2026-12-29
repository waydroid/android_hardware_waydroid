#include "display.h"
#include <android/gui/BnDisplayEventConnection.h>
#include <android/gui/BnWindowInfosPublisher.h>
#include <binder/IPCThreadState.h>
#include <gui/DisplayEventReceiver.h>
#include <gui/SchedulingPolicy.h>
#include <system/graphics.h>
#include <condition_variable>
#include <map>
#include <thread>

namespace android::waydroid {
using binder::Status;
using Event = DisplayEventReceiver::Event;
namespace {
// Android keeps settings such as display size under this ID. Same as with the HWC.
constexpr auto id = PhysicalDisplayId::fromPort(0);
constexpr nsecs_t margin = 2000000;

Status invalid() {
    return Status::fromExceptionCode(Status::EX_ILLEGAL_ARGUMENT);
}

gui::Size resolution() {
    gui::Size size;
    size.width = displayWidth;
    size.height = displayHeight;
    return size;
}

gui::VsyncEventData timeline(nsecs_t tick) {
    gui::VsyncEventData data{};
    const nsecs_t period = vsync.period;
    data.frameInterval = period;
    data.frameTimelinesLength = 3;
    // SurfaceFlinger's timing: at high rates one period is too short for an app's frame.
    const nsecs_t work = period + std::min<nsecs_t>(period, 8333333) - 1000000;
    const nsecs_t depth = (work + margin + period - 1) / period;
    for (unsigned i = 0; i < data.frameTimelinesLength; ++i) {
        auto present = tick + (i + depth) * period;
        data.frameTimelines[i] = {present / period, tick + i * period + work, present};
    }
    return data;
}

struct Channel {
    gui::BitTube pipe{gui::BitTube::DefaultSize};
    uint32_t rate = 0;
    bool once = false;
};
}  // namespace

void VsyncGrid::observe(nsecs_t time) {
    const nsecs_t length = period;
    nsecs_t error = (time - phase) % length;
    if (error > length / 2) error -= length;
    // A callback is late by scheduling noise. Follow the trend only.
    phase = (phase + error / 16 + length) % length;
}

class DisplayClock {
    std::vector<std::weak_ptr<Channel>> channels;
    bool stopped = false;
    nsecs_t last = 0;
    uint32_t count = 0;
    std::thread worker;

    void run() {
        std::unique_lock guard(lock);
        while (!stopped) {
            bool active = false;
            for (auto& weak : channels)
                if (auto c = weak.lock(); c && (c->rate || c->once)) active = true;
            if (!powered || !active) {
                changed.wait(guard);
                continue;
            }
            // All receivers share the same monotonic grid. Skip missed ticks.
            auto now = systemTime();
            auto next = vsync.next(now);
            // The grid can move back a little. Never repeat a refresh.
            if (next - last < vsync.period / 2) next += vsync.period;
            if (changed.wait_for(guard, std::chrono::nanoseconds(next - now),
                                 [&] { return stopped || !powered; }))
                continue;
            last = std::max(next, vsync.at(vsync.index(systemTime())));
            const auto tick = ++count;
            Event event{};
            event.header = {DisplayEventType::DISPLAY_EVENT_VSYNC, id, last};
            event.vsync.count = tick;
            event.vsync.vsyncData = timeline(event.header.timestamp);
            for (auto& weak : channels) {
                auto c = weak.lock();
                if (!c || (!c->once && (!c->rate || tick % c->rate))) continue;
                auto result = DisplayEventReceiver::sendEvents(&c->pipe, &event, 1);
                if (result == 1)
                    c->once = false;
                else if (result != -EAGAIN) {
                    c->rate = 0;
                    c->once = false;
                }
            }
        }
    }

  public:
    std::mutex lock;
    std::condition_variable changed;
    bool powered = true;

    DisplayClock() {
        worker = std::thread([this] { run(); });
    }
    ~DisplayClock() {
        {
            std::lock_guard guard(lock);
            stopped = true;
            changed.notify_one();
        }
        worker.join();
    }

    // A hotplug of a connected display makes DisplayManager reread its modes.
    void hotplug() {
        std::lock_guard guard(lock);
        Event event{};
        event.header = {DisplayEventType::DISPLAY_EVENT_HOTPLUG, id, systemTime()};
        event.hotplug.connected = true;
        for (auto& weak : channels)
            if (auto c = weak.lock()) DisplayEventReceiver::sendEvents(&c->pipe, &event, 1);
    }

    bool add(const std::shared_ptr<Channel>& channel) {
        std::lock_guard guard(lock);
        std::erase_if(channels, [](const auto& c) { return c.expired(); });
        if (channels.size() >= 256 || channel->pipe.initCheck() != OK) return false;
        channels.push_back(channel);
        return true;
    }
};

namespace {
class Events final : public gui::BnDisplayEventConnection {
    std::shared_ptr<DisplayClock> clock;
    std::shared_ptr<Channel> channel;

  public:
    Events(std::shared_ptr<DisplayClock> clock, std::shared_ptr<Channel> channel)
        : clock(std::move(clock)), channel(std::move(channel)) {}

    Status getSchedulingPolicy(gui::SchedulingPolicy* out) override {
        return gui::getSchedulingPolicy(out);
    }
    Status stealReceiveChannel(gui::BitTube* out) override {
        std::lock_guard guard(clock->lock);
        auto& tube = channel->pipe;
        if (tube.initCheck() != OK) return Status::fromExceptionCode(Status::EX_ILLEGAL_STATE);
        base::unique_fd send(dup(tube.getSendFd()));
        if (send.get() < 0) return Status::fromStatusT(-errno);
        Event event{};
        event.header = {DisplayEventType::DISPLAY_EVENT_HOTPLUG, id, systemTime()};
        event.hotplug.connected = true;
        if (DisplayEventReceiver::sendEvents(&tube, &event, 1) != 1)
            return Status::fromStatusT(DEAD_OBJECT);
        out->setReceiveFd(tube.moveReceiveFd());
        out->setSendFd(std::move(send));
        return Status::ok();
    }
    Status setVsyncRate(int32_t rate) override {
        if (rate < 0) return invalid();
        std::lock_guard guard(clock->lock);
        channel->rate = rate;
        channel->once = false;
        clock->changed.notify_one();
        return Status::ok();
    }
    Status requestNextVsync() override {
        std::lock_guard guard(clock->lock);
        if (!channel->rate) channel->once = true;
        clock->changed.notify_one();
        return Status::ok();
    }
    Status getLatestVsyncEventData(gui::ParcelableVsyncEventData* out) override {
        auto now = systemTime();
        out->vsync = timeline(vsync.at(vsync.index(now + margin)));
        return Status::ok();
    }
};
}  // namespace

class WindowPublisher : public gui::BnWindowInfosPublisher {
    std::mutex mutex;
    int64_t nextId = 1;
    struct Entry {
        sp<gui::IWindowInfosListener> listener;
        int64_t received = 0;
    };
    std::map<int64_t, Entry> listeners;

  public:
    void publish(const gui::WindowInfosUpdate& update) {
        std::vector<sp<gui::IWindowInfosListener>> targets;
        {
            std::lock_guard lock(mutex);
            for (auto& [key, entry] : listeners) targets.push_back(entry.listener);
        }
        for (auto& target : targets)
            if (!target->onWindowInfosChanged(update).isOk()) remove(target);
    }
    int64_t add(const sp<gui::IWindowInfosListener>& listener) {
        std::lock_guard lock(mutex);
        for (auto it = listeners.begin(); it != listeners.end();) {
            auto binder = IInterface::asBinder(it->second.listener);
            if (binder == IInterface::asBinder(listener)) return it->first;
            if (!binder->isBinderAlive())
                it = listeners.erase(it);
            else
                ++it;
        }
        listeners.emplace(nextId, Entry{listener});
        return nextId++;
    }
    void remove(const sp<gui::IWindowInfosListener>& listener) {
        std::lock_guard lock(mutex);
        std::erase_if(listeners, [&](const auto& pair) {
            return IInterface::asBinder(pair.second.listener) == IInterface::asBinder(listener);
        });
    }
    Status ackWindowInfosReceived(int64_t frame, int64_t key) override {
        std::lock_guard lock(mutex);
        auto it = listeners.find(key);
        if (it != listeners.end()) it->second.received = frame;
        return Status::ok();
    }
};

DisplayComposer::~DisplayComposer() = default;
Status DisplayComposer::addWindowInfosListener(const sp<gui::IWindowInfosListener>& listener,
                                               gui::WindowInfosListenerInfo* out) {
    if (IPCThreadState::self()->getCallingUid() != getuid())
        return Status::fromExceptionCode(Status::EX_SECURITY);
    out->listenerId = publisher->add(listener);
    out->windowInfosPublisher = publisher;
    return Status::ok();
}
void DisplayComposer::publishWindows(std::vector<gui::WindowInfo> windows,
                                     std::vector<gui::DisplayInfo> displays) {
    gui::DisplayInfo info;
    info.displayId = ui::LogicalDisplayId::DEFAULT;
    info.logicalWidth = resolution().width;
    info.logicalHeight = resolution().height;
    auto now = systemTime();
    displays.insert(displays.begin(), info);
    publisher->publish({std::move(windows), std::move(displays), vsync.index(now), now});
}
Status DisplayComposer::removeWindowInfosListener(const sp<gui::IWindowInfosListener>& listener) {
    if (IPCThreadState::self()->getCallingUid() != getuid())
        return Status::fromExceptionCode(Status::EX_SECURITY);
    publisher->remove(listener);
    return Status::ok();
}
DisplayComposer::DisplayComposer()
    : ISurfaceComposerDelegator(sp<gui::ISurfaceComposerDefault>::make()),
      clock(std::make_shared<DisplayClock>()),
      publisher(sp<WindowPublisher>::make()) {}

Status DisplayComposer::getPhysicalDisplayIds(std::vector<int64_t>* out) {
    *out = {int64_t(id.value)};
    return Status::ok();
}
Status DisplayComposer::getPhysicalDisplayToken(int64_t value, sp<IBinder>* out) {
    if (uint64_t(value) != id.value) return invalid();
    *out = token;
    return Status::ok();
}
Status DisplayComposer::getStaticDisplayInfo(int64_t value, gui::StaticDisplayInfo* out) {
    if (uint64_t(value) != id.value) return invalid();
    out->port = 1;
    out->density = displayDpi / 160.f;
    out->secure = false;
    return Status::ok();
}
Status DisplayComposer::getDynamicDisplayInfoFromId(int64_t value, gui::DynamicDisplayInfo* out) {
    if (uint64_t(value) != id.value) return invalid();
    gui::DisplayMode mode;
    mode.id = displayMode;
    mode.group = 0;
    mode.resolution = resolution();
    mode.xDpi = mode.yDpi = displayDpi;
    mode.peakRefreshRate = mode.vsyncRate = vsync.hz();
    mode.presentationDeadline = vsync.period;
    out->supportedDisplayModes = {mode};
    out->activeDisplayModeId = mode.id;
    out->supportedColorModes = {0};
    out->supportedRefreshRates = {vsync.hz()};
    out->renderFrameRate = vsync.hz();
    return Status::ok();
}
Status DisplayComposer::getDynamicDisplayInfoFromToken(const sp<IBinder>& display,
                                                       gui::DynamicDisplayInfo* out) {
    if (display != token) return invalid();
    return getDynamicDisplayInfoFromId(id.value, out);
}
Status DisplayComposer::getDisplayState(const sp<IBinder>& display, gui::DisplayState* out) {
    if (display != token) return invalid();
    out->layerStackSpaceRect = resolution();
    return Status::ok();
}
Status DisplayComposer::getDisplayStats(const sp<IBinder>& display, gui::DisplayStatInfo* out) {
    if (display && display != token) return invalid();
    out->vsyncTime = vsync.next(systemTime());
    out->vsyncPeriod = vsync.period;
    return Status::ok();
}
Status DisplayComposer::getDesiredDisplayModeSpecs(const sp<IBinder>& display,
                                                   gui::DisplayModeSpecs* out) {
    if (display != token) return invalid();
    auto& range = out->primaryRanges.physical;
    range.min = range.max = vsync.hz();
    out->primaryRanges.render = range;
    out->appRequestRanges = out->primaryRanges;
    return Status::ok();
}
Status DisplayComposer::setDesiredDisplayModeSpecs(const sp<IBinder>& display,
                                                   const gui::DisplayModeSpecs& in) {
    // WindowManager rounds rates, and can answer for the mode before a change.
    auto contains = [](const auto& range) { return range.min <= range.max && range.max > 0; };
    // The only mode, whichever id the caller saw before a resize.
    if (display != token || !contains(in.primaryRanges.physical) ||
        !contains(in.primaryRanges.render) || !contains(in.appRequestRanges.physical) ||
        !contains(in.appRequestRanges.render))
        return invalid();
    return Status::ok();
}
Status DisplayComposer::getBootDisplayModeSupport(bool* out) {
    *out = false;
    return Status::ok();
}
Status DisplayComposer::setActiveColorMode(const sp<IBinder>& display, int32_t color) {
    return display == token && color == 0 ? Status::ok() : invalid();
}
Status DisplayComposer::isWideColorDisplay(const sp<IBinder>& display, bool* out) {
    if (display != token) return invalid();
    *out = false;
    return Status::ok();
}
Status DisplayComposer::getMaxAcquiredBufferCount(int32_t* out) {
    *out = maxAcquired;
    return Status::ok();
}
Status DisplayComposer::getCompositionPreference(gui::CompositionPreference* out) {
    out->defaultDataspace = out->wideColorGamutDataspace = HAL_DATASPACE_V0_SRGB;
    out->defaultPixelFormat = out->wideColorGamutPixelFormat = PIXEL_FORMAT_RGBA_8888;
    return Status::ok();
}
Status DisplayComposer::setPowerMode(const sp<IBinder>& display, int32_t mode) {
    auto uid = IPCThreadState::self()->getCallingUid();
    if (uid != 0 && uid != 1000) return Status::fromExceptionCode(Status::EX_SECURITY);
    if (display != token || (mode != 0 && mode != 2)) return invalid();
    std::lock_guard guard(clock->lock);
    clock->powered = mode == 2;
    clock->changed.notify_one();
    return Status::ok();
}
void DisplayComposer::setPeriod(nsecs_t period) {
    if (period <= 0 || std::abs(period - vsync.period) < period / 200) return;
    vsync.period = period;
    displayMode++;
    clock->hotplug();
}
void DisplayComposer::resize(int width, int height) {
    displayWidth = width;
    displayHeight = height;
    displayMode++;
    clock->hotplug();
}
Status DisplayComposer::createDisplayEventConnection(VsyncSource, EventRegistration,
                                                     const sp<IBinder>&,
                                                     sp<gui::IDisplayEventConnection>* out) {
    auto channel = std::make_shared<Channel>();
    if (!clock->add(channel)) return Status::fromStatusT(NO_MEMORY);
    *out = sp<Events>::make(clock, channel);
    return Status::ok();
}
}  // namespace android::waydroid
