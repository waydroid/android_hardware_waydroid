#include "clipboard.h"
#include "card-input.h"
#include <android-base/unique_fd.h>
#include <android/log.h>
#include <fcntl.h>
#include <hidl/HidlTransportSupport.h>
#include <hwbinder/IPCThreadState.h>
#include <hwbinder/ProcessState.h>
#include <private/android_filesystem_config.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <utils/SystemClock.h>
#include <utils/Unicode.h>
#include <vendor/waydroid/clipboard/1.0/IWaydroidClipboard.h>
#include <algorithm>
#include <functional>
#include <mutex>
#include <utility>

namespace clipboard {
namespace {

using android::base::unique_fd;
using android::elapsedRealtime;
using android::hardware::hidl_string;
using android::hardware::hidl_vec;
using android::hardware::Return;
using vendor::waydroid::clipboard::V1_0::IWaydroidClipboard;

constexpr size_t maxText = 256 * 1024;
constexpr size_t maxImage = 32 * 1024 * 1024;
constexpr size_t maxTransfers = 12;
constexpr const char* textTypes[] = {"text/plain;charset=utf-8", "text/plain;charset=UTF-8",
                                     "UTF8_STRING", "text/plain"};
constexpr const char* imageTypes[] = {"image/png", "image/jpeg", "image/webp", "image/gif",
                                      "image/bmp"};
// Marks our own selection, so a card gaining focus does not read it back.
constexpr const char* ownType = "application/x-waydroid-clip";

struct {
    std::mutex lock;
    int wake = -1;
    Clip clip;
    uint64_t generation = 0;
    int64_t publishBy = 0;
    bool unread = false;
    Clip drag;
} state;

bool isImage(const std::string& mime) { return mime.starts_with("image/"); }

size_t limit(const std::string& mime) { return isImage(mime) ? maxImage : maxText; }

bool valid(const Format& format) {
    const auto& data = *format.data;
    if (data.empty() || data.size() > limit(format.mime)) return false;
    return isImage(format.mime) ||
            (data.find('\0') == std::string::npos &&
             utf8_to_utf16_length(reinterpret_cast<const uint8_t*>(data.data()), data.size()) >= 0);
}

bool sameClip(const Clip& a, const Clip& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& x, const auto& y) {
        return x.mime == y.mime && *x.data == *y.data;
    });
}

std::shared_ptr<const std::string> readFile(int fd, size_t most) {
    struct stat info;
    if (fstat(fd, &info) || info.st_size <= 0 || size_t(info.st_size) > most) return nullptr;
    auto data = std::make_shared<std::string>(info.st_size, '\0');
    for (size_t at = 0; at < data->size();) {
        ssize_t n = TEMP_FAILURE_RETRY(pread(fd, data->data() + at, data->size() - at, at));
        if (n <= 0) return nullptr;
        at += n;
    }
    return data;
}

class Service final : public IWaydroidClipboard {
    bool fromSystem() const {
        return android::hardware::IPCThreadState::self()->getCallingUid() == AID_SYSTEM;
    }

    static void set(Clip clip) {
        std::lock_guard guard(state.lock);
        ++state.generation;
        state.unread = false;
        state.publishBy = 0;
        if (clip.empty()) return;
        state.clip = std::move(clip);
        state.publishBy = elapsedRealtime() + 1500;
        eventfd_write(state.wake, 1);
    }

    static Clip take() {
        std::lock_guard guard(state.lock);
        // ClipboardService keeps its own copy and polls on every access.
        return std::exchange(state.unread, false) ? state.clip : Clip();
    }

    Return<void> sendClipboardData(const hidl_string& value) override {
        if (!fromSystem()) return {};
        Clip clip;
        if (value.size() <= maxText)
            clip.push_back({"text/plain", std::make_shared<std::string>(value.c_str(), value.size())});
        set(std::move(clip));
        return {};
    }

    Return<bool> setClip(const hidl_vec<IWaydroidClipboard::Format>& formats) override {
        if (!fromSystem()) return false;
        set(read(formats));
        return true;
    }

    Return<bool> setDrag(const hidl_vec<IWaydroidClipboard::Format>& formats) override {
        if (!fromSystem()) return false;
        auto drag = read(formats);
        std::lock_guard guard(state.lock);
        state.drag = std::move(drag);
        return true;
    }

    static Clip read(const hidl_vec<IWaydroidClipboard::Format>& formats) {
        Clip clip;
        for (const auto& format : formats) {
            const auto* handle = format.data.getNativeHandle();
            std::string mime = format.mime;
            if (clip.size() == 4 || !handle || handle->numFds != 1) break;
            if (mime != "text/plain" && mime != "text/html" && !isImage(mime)) continue;
            auto data = readFile(handle->data[0], limit(mime));
            if (data) clip.push_back({std::move(mime), std::move(data)});
        }
        return clip;
    }

    Return<void> getClip(getClip_cb reply) override {
        Clip clip = fromSystem() ? take() : Clip();
        std::vector<unique_fd> files;
        std::vector<native_handle_t*> handles;
        std::vector<IWaydroidClipboard::Format> formats;
        for (const auto& format : clip) {
            unique_fd file(writeFile(*format.data));
            auto* handle = file.ok() ? native_handle_create(1, 0) : nullptr;
            if (!handle) continue;
            handle->data[0] = file.get();
            files.push_back(std::move(file));
            handles.push_back(handle);
            formats.push_back({format.mime, handle});
        }
        reply(true, formats);
        for (auto* handle : handles) native_handle_delete(handle);
        return {};
    }

    Return<void> getClipboardData(getClipboardData_cb reply) override {
        std::string text;
        if (fromSystem())
            for (const auto& format : take())
                if (format.mime == "text/plain") text = *format.data;
        reply(text);
        return {};
    }
};

// A host clip being read. The last transfer to end hands over what arrived.
struct Incoming {
    uint64_t generation = 0;
    Clip clip;
    std::function<void(Clip&)> dropped;

    ~Incoming() {
        if (dropped) {
            dropped(clip);
            return;
        }
        std::lock_guard guard(state.lock);
        if (clip.empty() || generation != state.generation || sameClip(clip, state.clip)) return;
        state.clip = std::move(clip);
        state.unread = true;
        state.publishBy = 0;
    }
};

// Never wait for a pipe on the Wayland thread.
struct Transfer {
    unique_fd fd;
    Format format;
    std::shared_ptr<Incoming> incoming;
    std::string data;
    size_t offset = 0;
    int64_t started = elapsedRealtime(), progress = started;

    short events() const { return incoming ? POLLIN : POLLOUT; }
    int64_t deadline() const { return std::min(progress + 2000, started + 15000); }

    bool step() {
        if (!incoming) {
            ssize_t n = write(fd.get(), format.data->data() + offset, format.data->size() - offset);
            if (n < 0) return errno == EAGAIN || errno == EINTR;
            offset += n;
            progress = elapsedRealtime();
            return n && offset < format.data->size();
        }
        char buf[65536];
        ssize_t n = read(fd.get(), buf, sizeof(buf));
        if (n < 0) return errno == EAGAIN || errno == EINTR;
        if (n > 0) {
            progress = elapsedRealtime();
            data.append(buf, n);
            return data.size() <= limit(format.mime);
        }
        format.data = std::make_shared<std::string>(std::move(data));
        if (valid(format)) incoming->clip.push_back(std::move(format));
        return false;
    }
};
std::vector<Transfer> transfers;

bool nonblocking(int fd) {
    auto flags = fcntl(fd, F_GETFL);
    return flags >= 0 && !fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void sendClip(void* data, wl_data_source* source, const char* mime, int fd) {
    unique_fd pipe(fd);
    if (transfers.size() == maxTransfers || !nonblocking(fd)) return;
    std::string wanted = mime;
    for (auto type : textTypes)
        if (wanted == type) wanted = "text/plain";
    const auto& device = *static_cast<Device*>(data);
    for (const auto& format : source == device.dragSource ? device.dragClip : device.clip) {
        if (format.mime != wanted) continue;
        transfers.push_back({std::move(pipe), format, nullptr});
        break;
    }
}

void offered(void* data, wl_data_device*, wl_data_offer* offer) {
    static const wl_data_offer_listener listener = {
        .offer = [](void* data, wl_data_offer*, const char* mime) {
            auto& types = *static_cast<std::set<std::string>*>(data);
            if (types.size() < 64) types.insert(mime);
        },
        .source_actions = [](void*, wl_data_offer*, uint32_t) {},
        .action = [](void*, wl_data_offer*, uint32_t) {},
    };
    auto& types = static_cast<Device*>(data)->offers[offer];
    wl_data_offer_add_listener(offer, &listener, &types);
}

bool receive(wl_data_offer* offer, const std::set<std::string>& types,
             std::function<void(Clip&)> dropped = nullptr) {
    if (types.contains(ownType) && !dropped) return false;
    std::shared_ptr<Incoming> incoming;
    auto want = [&](const char* type, const char* mime) {
        int fds[2];
        if (!types.contains(type) || transfers.size() == maxTransfers) return false;
        if (pipe2(fds, O_CLOEXEC)) return false;
        unique_fd input(fds[0]), output(fds[1]);
        if (!nonblocking(input.get())) return false;
        if (!incoming) {
            incoming = std::make_shared<Incoming>();
            incoming->dropped = dropped;
            std::lock_guard guard(state.lock);
            if (!dropped) incoming->generation = ++state.generation;
        }
        wl_data_offer_receive(offer, type, output.get());
        transfers.push_back({std::move(input), {mime, nullptr}, incoming});
        return true;
    };
    for (auto type : textTypes)
        if (want(type, "text/plain")) break;
    want("text/html", "text/html");
    for (auto type : imageTypes)
        if (want(type, type)) break;
    return incoming != nullptr;
}

void discard(Device& device, wl_data_offer* offer) {
    if (!offer) return;
    device.offers.erase(offer);
    wl_data_offer_destroy(offer);
}

const char* preferred(const std::set<std::string>& types) {
    for (auto type : textTypes)
        if (types.contains(type)) return type;
    for (auto type : imageTypes)
        if (types.contains(type)) return type;
    return nullptr;
}

void dragEnter(void* data, wl_data_device*, uint32_t serial, wl_surface*, wl_fixed_t x,
               wl_fixed_t y, wl_data_offer* offer) {
    auto& device = *static_cast<Device*>(data);
    device.dragged = offer;
    device.dragX = x;
    device.dragY = y;
    if (!offer) return;
    auto* type = device.input ? preferred(device.offers[offer]) : nullptr;
    wl_data_offer_accept(offer, serial, type);
    if (wl_data_offer_get_version(offer) >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION) {
        uint32_t copy = type ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : 0;
        wl_data_offer_set_actions(offer, copy, copy);
    }
}

void dragDrop(void* data, wl_data_device*) {
    auto& device = *static_cast<Device*>(data);
    auto* offer = std::exchange(device.dragged, nullptr);
    if (!offer) return;
    int x = device.dragX, y = device.dragY;
    if (!preferred(device.offers[offer]) || !device.input || !device.input->application ||
        !seat_map(&device.input->target, &x, &y)) {
        discard(device, offer);
        return;
    }
    // The source keeps its data until the offer is finished.
    auto dropped = [offer, x, y, app = device.input->application,
                     self = std::weak_ptr(device.self)](Clip& clip) {
        if (auto device = self.lock()) {
            if (!clip.empty() &&
                wl_data_offer_get_version(offer) >= WL_DATA_OFFER_FINISH_SINCE_VERSION)
                wl_data_offer_finish(offer);
            discard(**device, offer);
        }
        if (!clip.empty()) dropOnApp(app, x, y, clip);
    };
    if (!receive(offer, device.offers[offer], std::move(dropped))) discard(device, offer);
}

}  // namespace

int writeFile(const std::string& data) {
    unique_fd fd(memfd_create("clip", MFD_CLOEXEC));
    for (size_t at = 0; fd.ok() && at < data.size();) {
        ssize_t n = TEMP_FAILURE_RETRY(pwrite(fd.get(), data.data() + at, data.size() - at, at));
        if (n <= 0) return -1;
        at += n;
    }
    return fd.release();
}

void start(int wake) {
    if (access("/dev/hwbinder", R_OK | W_OK)) return;
    auto process = android::hardware::ProcessState::self();
    android::hardware::configureRpcThreadpool(std::max<size_t>(2, process->getMaxThreads()), false);
    process->startThreadPool();
    state.wake = wake;
    auto status = android::sp<Service>::make()->registerAsService();
    if (status != android::OK) {
        state.wake = -1;
        __android_log_print(ANDROID_LOG_WARN, "Wayflinger", "clipboard registration: %d", status);
    }
}

void Device::watch(wl_seat* seat) {
    if (state.wake < 0 || !seat || !manager || device) return;
    static const wl_data_device_listener listener = {
        .data_offer = offered,
        .enter = dragEnter,
        .leave = [](void* data, wl_data_device*) {
            auto& device = *static_cast<Device*>(data);
            discard(device, std::exchange(device.dragged, nullptr));
        },
        .motion = [](void* data, wl_data_device*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
            auto& device = *static_cast<Device*>(data);
            device.dragX = x;
            device.dragY = y;
        },
        .drop = dragDrop,
        .selection = [](void* data, wl_data_device*, wl_data_offer* offer) {
            if (!offer) return;
            auto& device = *static_cast<Device*>(data);
            receive(offer, device.offers[offer]);
            discard(device, offer);
        },
    };
    self = std::make_shared<Device*>(this);
    device = wl_data_device_manager_get_data_device(manager, seat);
    wl_data_device_add_listener(device, &listener, this);
}

static void endSource(void* data, wl_data_source* source) {
    auto& owner = *static_cast<Device*>(data);
    bool drag = source == owner.dragSource;
    (drag ? owner.dragSource : owner.source) = nullptr;
    (drag ? owner.dragClip : owner.clip).clear();
    wl_data_source_destroy(source);
}

static wl_data_source* offerClip(Device& device, const Clip& clip) {
    static const wl_data_source_listener listener = {
        .target = [](void*, wl_data_source*, const char*) {},
        .send = sendClip,
        .cancelled = endSource,
        .dnd_drop_performed = [](void*, wl_data_source*) {},
        .dnd_finished = endSource,
        .action = [](void*, wl_data_source*, uint32_t) {},
    };
    auto* source = wl_data_device_manager_create_data_source(device.manager);
    wl_data_source_add_listener(source, &listener, &device);
    wl_data_source_offer(source, ownType);
    for (const auto& format : clip) {
        if (format.mime != "text/plain") wl_data_source_offer(source, format.mime.c_str());
        else for (auto type : textTypes) wl_data_source_offer(source, type);
    }
    return source;
}

bool Device::startDrag(wl_surface* origin, uint32_t serial) {
    if (!device || dragSource || wl_data_device_get_version(device) < 3) return false;
    {
        std::lock_guard guard(state.lock);
        if (state.drag.empty()) return false;
        dragClip = std::exchange(state.drag, {});
    }
    dragSource = offerClip(*this, dragClip);
    wl_data_source_set_actions(dragSource, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    wl_data_device_start_drag(device, dragSource, origin, nullptr, serial);
    cancelAndroidDrag();
    return true;
}

void Device::publish(uint32_t serial) {
    if (!device) return;
    {
        std::lock_guard guard(state.lock);
        if (!state.publishBy) return;
        auto deadline = std::exchange(state.publishBy, 0);
        if (elapsedRealtime() > deadline) return;
        clip = state.clip;
    }
    if (source) wl_data_source_destroy(source);
    source = offerClip(*this, clip);
    wl_data_device_set_selection(device, source, serial);
}

void Device::disconnect() {
    if (source) wl_data_source_destroy(source);
    source = nullptr;
    clip.clear();
    if (dragSource) wl_data_source_destroy(dragSource);
    dragSource = nullptr;
    dragClip.clear();
    dragged = nullptr;
    self.reset();
    for (auto& [offer, mime] : offers) wl_data_offer_destroy(offer);
    offers.clear();
    if (!device) return;
    if (wl_data_device_get_version(device) >= WL_DATA_DEVICE_RELEASE_SINCE_VERSION)
        wl_data_device_release(device);
    else wl_data_device_destroy(device);
    device = nullptr;
}

void pollTransfers(std::vector<pollfd>& fds, int& timeout) {
    for (auto& transfer : transfers) {
        fds.push_back({transfer.fd.get(), transfer.events(), 0});
        int left = std::max<int64_t>(0, transfer.deadline() - elapsedRealtime());
        if (timeout < 0 || left < timeout) timeout = left;
    }
}

void dispatch(const pollfd* fds) {
    for (size_t i = transfers.size(); i-- > 0;) {
        auto& transfer = transfers[i];
        if (elapsedRealtime() >= transfer.deadline() || (fds[i].revents && !transfer.step()))
            transfers.erase(transfers.begin() + i);
    }
}

}  // namespace clipboard
