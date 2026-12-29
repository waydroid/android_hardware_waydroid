#include <binder/IServiceManager.h>
#include <fcntl.h>
#include <gui/DisplayEventReceiver.h>
#include <gui/SurfaceComposerClient.h>
#include <linux/android/binderfs.h>
#include <poll.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <ui/DisplayState.h>
#include <ui/DynamicDisplayInfo.h>
#include "platform.h"

using namespace android;
using Client = SurfaceComposerClient;
using Type = DisplayEventType;

int launchTestNamespace(const char* script) {
    if (unshare(CLONE_NEWNS) || mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr))
        return 1;
    char dir[] = "/data/local/tmp/sf-isolated.XXXXXX";
    if (!mkdtemp(dir) || mount("binder", dir, "binder", 0, nullptr)) return 1;
    std::string path(dir);
    int fd = open((path + "/binder-control").c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return 1;
    binderfs_device device{};
    strcpy(device.name, "sf-test");
    if (ioctl(fd, BINDER_CTL_ADD, &device) ||
        mount((path + "/sf-test").c_str(), "/dev/binder", nullptr, MS_BIND, nullptr)) {
        perror("private binder");
        return 1;
    }
    execl("/system/bin/sh", "sh", script, dir, nullptr);
    return 1;
}

#define CHECK(expr)                                 \
    do {                                            \
        if (!(expr)) {                              \
            fprintf(stderr, "failed: %s\n", #expr); \
            return 1;                               \
        }                                           \
    } while (0)

int testDisplay() {
    auto ids = Client::getPhysicalDisplayIds();
    CHECK(ids.size() == 1);
    auto id = ids.front();
    auto token = Client::getPhysicalDisplayToken(id);
    CHECK(token && token == Client::getPhysicalDisplayToken(id));
    CHECK(!Client::getPhysicalDisplayToken(PhysicalDisplayId::fromPort(99)));
    ui::StaticDisplayInfo info{};
    ui::DynamicDisplayInfo dynamic{};
    ui::DisplayMode mode{};
    ui::DisplayState state{};
    gui::DisplayModeSpecs specs;
    CHECK(Client::getStaticDisplayInfo(id.value, &info) == OK && !info.secure && info.density == 1);
    CHECK(Client::getDynamicDisplayInfoFromId(id.value, &dynamic) == OK &&
          dynamic.supportedDisplayModes.size() == 1);
    CHECK(Client::getDisplayState(token, &state) == OK);
    CHECK(Client::getActiveDisplayMode(token, &mode) == OK && std::abs(mode.vsyncRate - 60) < .01f);
    CHECK(mode.resolution == state.layerStackSpaceRect && mode.resolution.width == 1280 &&
          mode.resolution.height == 720);
    CHECK(Client::getDesiredDisplayModeSpecs(token, &specs) == OK && specs.defaultMode == mode.id);
    CHECK(Client::setDesiredDisplayModeSpecs(token, specs) == OK);
    specs.defaultMode++;
    CHECK(Client::setDesiredDisplayModeSpecs(token, specs) != OK);
    printf("physical display %dx%d %.0f Hz\n", mode.resolution.width, mode.resolution.height,
           mode.vsyncRate);
    DisplayEventReceiver client, second;
    DisplayEventReceiver::Event event{};
    auto read = [&](DisplayEventReceiver& source, Type type) {
        pollfd fd{source.getFd(), POLLIN, 0};
        return poll(&fd, 1, 1000) == 1 && source.getEvents(&event, 1) == 1 &&
               event.header.type == type && event.header.displayId == id;
    };
    auto quiet = [](DisplayEventReceiver& source) {
        pollfd fd{source.getFd(), POLLIN, 0};
        return poll(&fd, 1, 70) == 0;
    };
    CHECK(client.initCheck() == OK && second.initCheck() == OK);
    CHECK(read(client, Type::DISPLAY_EVENT_HOTPLUG) && event.hotplug.connected);
    CHECK(read(second, Type::DISPLAY_EVENT_HOTPLUG) && event.hotplug.connected);
    CHECK(quiet(client));
    CHECK(client.requestNextVsync() == OK && read(client, Type::DISPLAY_EVENT_VSYNC));
    const auto& data = event.vsync.vsyncData;
    CHECK(data.frameTimelinesLength && data.frameInterval == 16666667);
    CHECK(data.preferredDeadlineTimestamp() > event.header.timestamp &&
          data.preferredExpectedPresentationTime() > data.preferredDeadlineTimestamp());
    CHECK(quiet(client) && quiet(second));
    gui::ParcelableVsyncEventData latest;
    CHECK(client.getLatestVsyncEventData(&latest) == OK &&
          latest.vsync.frameInterval == data.frameInterval);
    Client::setDisplayPowerMode(token, 0);
    CHECK(client.requestNextVsync() == OK && quiet(client));
    Client::setDisplayPowerMode(token, 2);
    CHECK(read(client, Type::DISPLAY_EVENT_VSYNC));
    CHECK(second.setVsyncRate(2) == OK && read(second, Type::DISPLAY_EVENT_VSYNC));
    auto previous = event.vsync.count;
    CHECK(read(second, Type::DISPLAY_EVENT_VSYNC) && event.vsync.count > previous &&
          (event.vsync.count - previous) % 2 == 0);
    CHECK(second.setVsyncRate(0) == OK && quiet(client));
    puts("display events passed");
    return 0;
}
