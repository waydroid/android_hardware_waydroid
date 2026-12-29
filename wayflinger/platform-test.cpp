#include "platform.h"

#include <android/os/BnServiceManager.h>
#include <binder/IServiceManagerUnitTestHelper.h>
#include <binder/ProcessState.h>
#include <gui/SurfaceComposerClient.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <condition_variable>
#include <mutex>

using namespace android;
using binder::Status;

namespace {
// Route only this test process through the isolated services.
class TestServices final : public os::IServiceManagerDelegator {
    static std::string route(const std::string& name) {
        if (name == "SurfaceFlinger") return kLegacy;
        if (name == "SurfaceFlingerAIDL") return kAidl;
        return name;
    }

  public:
    using IServiceManagerDelegator::IServiceManagerDelegator;
    Status getService2(const std::string& name, os::Service* result) override {
        return getImpl()->getService2(route(name), result);
    }
    Status checkService2(const std::string& name, os::Service* result) override {
        return getImpl()->checkService2(route(name), result);
    }
};

sp<GraphicBuffer> fill(int width, int height, uint32_t color, PixelFormat format = PIXEL_FORMAT_RGBA_8888) {
    auto b = sp<GraphicBuffer>::make(
            width, height, format, 1,
            uint64_t(GraphicBuffer::USAGE_SW_READ_OFTEN | GraphicBuffer::USAGE_SW_WRITE_OFTEN),
            "sf-platform");
    void* bits = nullptr;
    if (b->initCheck() != OK || b->lock(GraphicBuffer::USAGE_SW_WRITE_OFTEN, &bits) != OK)
        return nullptr;
    for (int y = 0; y < height; ++y)
        std::fill_n(static_cast<uint32_t*>(bits) + y * b->getStride(), width, color);
    if (b->unlock() != OK) return nullptr;
    return b;
}

}  // namespace

int testClient(bool abandon) {
    auto context = ProcessState::self()->getContextObject(nullptr);
    auto services = sp<TestServices>::make(interface_cast<os::IServiceManager>(context));
    setDefaultServiceManager(getServiceManagerShimFromAidlServiceManagerForTests(services));
    auto controller = defaultServiceManager()->checkService(String16(kTasks));
    if (!controller) return 13;
    auto token = sp<BBinder>::make();
    auto request = [&](TaskCommand code, const sp<IBinder>& key,
                       const sp<IBinder>& handle = nullptr) {
        Parcel data, reply;
        data.writeInt32(kTaskId);
        data.writeStrongBinder(key);
        if (handle) data.writeStrongBinder(handle);
        return controller->transact(code, data, &reply);
    };
    if (request(OpenTask, token) != OK || request(OpenTask, token) == OK) return 14;
    auto client = sp<SurfaceComposerClient>::make();
    if (client->initCheck() != OK) return 1;
    using C = gui::ISurfaceComposerClient;
    auto root = client->createSurface(String8("task"), 0, 0, PIXEL_FORMAT_RGBA_8888,
                                      C::eFXSurfaceContainer);
    if (!root) return 2;
    auto invalid = client->createSurface(String8("orphan"), 0, 0, PIXEL_FORMAT_RGBA_8888,
                                         C::eFXSurfaceContainer, sp<BBinder>::make());
    if (invalid) return 7;
    puts("orphan rejected");
    auto base = client->createSurface(String8("activity"), 480, 320, PIXEL_FORMAT_RGBA_8888,
                                      C::eFXSurfaceBufferState, root->getHandle());
    auto dialog = client->createSurface(String8("dialog"), 180, 120, PIXEL_FORMAT_RGBA_8888,
                                        C::eFXSurfaceBufferState, root->getHandle());
    if (!base || !dialog) return 3;
    SurfaceComposerClient::Transaction unbound;
    if (unbound.hide(base).apply() == OK) return 17;
    if (request(BindRoot, token, dialog->getHandle()) == OK ||
        request(BindRoot, sp<BBinder>::make(), root->getHandle()) == OK ||
        request(BindRoot, token, root->getHandle()) != OK)
        return 15;
    auto blue = fill(480, 320, 0xff685210);
    auto gold = fill(180, 120, 0x0045b3ff, PIXEL_FORMAT_RGBX_8888);
    if (!blue || !gold) return 4;

    std::mutex lock;
    std::condition_variable done;
    int releases = 0, completions = 0;
    const auto goldId = gold->getId();
    bool releasedBlue = false, releasedGold = false;
    auto release = [&](const ReleaseCallbackId& id, const sp<Fence>&, std::optional<uint32_t>) {
        std::lock_guard guard(lock);
        if (id == ReleaseCallbackId(blue->getId(), 1)) releasedBlue = true;
        if (id == ReleaseCallbackId(goldId, 2)) releasedGold = true;
        if (releases >= 2 && !(id == ReleaseCallbackId(goldId, releases + 1))) abort();
        printf("released %d\n", ++releases);
        done.notify_all();
    };
    // A pollable stand-in for sync_wait, without a kernel sw_sync device.
    auto delayed = sp<Fence>::make(eventfd(0, EFD_CLOEXEC));
    auto timeout = sp<Fence>::make(eventfd(0, EFD_CLOEXEC));
    if (!delayed->isValid() || !timeout->isValid()) return 9;
    for (int step = 1; step <= 9; ++step) {
        if (step == 2) {
            SurfaceComposerClient::Transaction invalidDelta;
            invalidDelta.hide(base).setMatrix(dialog, 2, 0, 0, 2);
            if (invalidDelta.apply() == OK) return 8;
            puts("unsupported delta rejected");
        }
        SurfaceComposerClient::Transaction t;
        if (step == 1) {
            t.setPosition(root, 20, 20).setLayer(base, 0).setLayer(dialog, 1);
            t.setBuffer(base, blue, delayed, 1, 0, release);
        }
        if (step == 2) {
            t.setBuffer(dialog, gold, Fence::NO_FENCE, 2, 0, release);
        }
        if (step >= 3 && step <= 5)
            t.setBuffer(dialog, gold, step == 5 ? timeout : Fence::NO_FENCE, step, 0, release);
        if (step == 5) t.hide(base);
        t.setPosition(dialog, step == 9 ? 160 : step * 40, 90);
        t.addTransactionCompletedCallback(
                [&, step](void*, nsecs_t latch, const sp<Fence>&,
                          const std::vector<SurfaceControlStats>&) {
                    std::lock_guard guard(lock);
                    if ((latch < 0) == (step == 5) && step == completions + 1) ++completions;
                    printf("completed %d\n", completions);
                    done.notify_all();
                },
                nullptr);
        auto status = t.apply();
        if (status != OK) {
            fprintf(stderr, "submission failed: %d\n", status);
            return 5;
        }
        if (abandon && step == 4) {
            usleep(50000);
            _exit(0);
        }
        if (step != 9) continue;
        gold.clear();
        std::unique_lock guard(lock);
        if (done.wait_for(guard, std::chrono::milliseconds(100),
                          [&] { return releases || completions; }))
            return 10;
        SurfaceComposerClient::Transaction overflow;
        overflow.hide(base);
        if (overflow.apply() != WOULD_BLOCK) return 12;
        puts("queue limit verified");
        if (eventfd_write(delayed->get(), 1)) return 11;
        if (!done.wait_for(guard, std::chrono::seconds(4), [&] {
                return releasedBlue && releasedGold && releases == 5 && completions == step;
            }))
            return 6;
    }
    printf("platform test passed pid=%d\n", getpid());
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGUSR1);
    int signal;
    if (getenv("SF_TEST_CLEAR")) {
        if (sigwait(&signals, &signal)) return 18;
        SurfaceComposerClient::Transaction clear;
        if (clear.setBuffer(dialog, nullptr).apply() != OK) return 19;
        puts("dialog cleared");
    }
    if (sigwait(&signals, &signal) || request(CloseTask, token) != OK) return 16;
    puts("task closed");
    return 0;
}

int testProducer() {
    using C = gui::ISurfaceComposerClient;
    auto client = sp<SurfaceComposerClient>::make();
    if (client->initCheck() != OK) return 1;
    auto layer = client->createSurface(String8("Short-lived producer"), 16, 16,
                                       PIXEL_FORMAT_RGBA_8888, int(C::eFXSurfaceBufferState) | C::eHidden);
    auto buffer = fill(16, 16, 0xff000000);
    if (!layer || !buffer) return 2;
    SurfaceComposerClient::Transaction t;
    t.setBuffer(layer, buffer).reparent(layer, nullptr);
    if (t.apply() != OK) return 3;
    // Exit without libgui's normal buffer eviction.
    _exit(0);
}
