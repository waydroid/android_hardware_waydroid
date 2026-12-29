#pragma once
#include <android/gui/BnSurfaceComposer.h>
#include <gui/DisplayInfo.h>
#include <atomic>
#include <memory>

namespace android::waydroid {
// The display's refreshes, at phase + n * period. Both follow the host.
struct VsyncGrid {
    std::atomic<nsecs_t> period = 16666667, phase = 0;
    int64_t index(nsecs_t time) const { return (time - phase) / period; }
    nsecs_t at(int64_t index) const { return phase + index * period; }
    nsecs_t next(nsecs_t time) const { return at(index(time) + 1); }
    float hz() const { return 1e9f / period; }
    // Move towards a refresh seen at this time.
    void observe(nsecs_t time);
};
inline VsyncGrid vsync;
// Buffers of one layer: one shown, one the host is about to release and one waiting
// for its next frame. BLAST holds back releases that name a lower number.
constexpr int maxAcquired = 3;
inline std::atomic<int> displayWidth = 1280, displayHeight = 720, displayMode = 0;
inline int displayDpi = 160;
class DisplayClock;
class WindowPublisher;

class DisplayComposer : public gui::ISurfaceComposerDelegator {
    const sp<IBinder> token = sp<BBinder>::make();
    std::shared_ptr<DisplayClock> clock;
    sp<WindowPublisher> publisher;

  public:
    using Status = binder::Status;
    DisplayComposer();
    void publishWindows(std::vector<gui::WindowInfo> windows,
                        std::vector<gui::DisplayInfo> secondary = {});
    // Gives the display a new mode of this size and tells DisplayManager.
    void resize(int width, int height);
    // Gives the display a new mode when the host refreshes at another rate.
    void setPeriod(nsecs_t period);
    bool ownsDisplay(const sp<IBinder>& handle) const { return handle == token; }
    ~DisplayComposer() override;
    Status addWindowInfosListener(const sp<gui::IWindowInfosListener>&,
                                  gui::WindowInfosListenerInfo*) override;
    Status removeWindowInfosListener(const sp<gui::IWindowInfosListener>&) override;
    Status getPhysicalDisplayIds(std::vector<int64_t>*) override;
    Status getPhysicalDisplayToken(int64_t, sp<IBinder>*) override;
    Status getStaticDisplayInfo(int64_t, gui::StaticDisplayInfo*) override;
    Status getDynamicDisplayInfoFromId(int64_t, gui::DynamicDisplayInfo*) override;
    Status getDynamicDisplayInfoFromToken(const sp<IBinder>&, gui::DynamicDisplayInfo*) override;
    Status getDisplayState(const sp<IBinder>&, gui::DisplayState*) override;
    Status getDisplayStats(const sp<IBinder>&, gui::DisplayStatInfo*) override;
    Status getDesiredDisplayModeSpecs(const sp<IBinder>&, gui::DisplayModeSpecs*) override;
    Status setDesiredDisplayModeSpecs(const sp<IBinder>&, const gui::DisplayModeSpecs&) override;
    Status getBootDisplayModeSupport(bool*) override;
    Status setActiveColorMode(const sp<IBinder>&, int32_t) override;
    Status getDisplayBrightnessSupport(const sp<IBinder>& display, bool* out) override {
        if (display != token) return Status::fromExceptionCode(Status::EX_ILLEGAL_ARGUMENT);
        *out = false;
        return Status::ok();
    }
    Status isWideColorDisplay(const sp<IBinder>&, bool*) override;
    Status getMaxAcquiredBufferCount(int32_t*) override;
    Status getCompositionPreference(gui::CompositionPreference*) override;
    Status setPowerMode(const sp<IBinder>&, int32_t) override;
    Status createDisplayEventConnection(VsyncSource, EventRegistration, const sp<IBinder>&,
                                        sp<gui::IDisplayEventConnection>*) override;
};
}  // namespace android::waydroid
