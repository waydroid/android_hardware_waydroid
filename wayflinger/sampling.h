#pragma once
#include "layers.h"
#include <android/gui/IRegionSamplingListener.h>
#include <android/gui/RegionSamplingDescriptor.h>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

// Reports the median brightness behind a layer, as the navigation handle needs.
class RegionSampler {
  public:
    using Listener = android::sp<android::gui::IRegionSamplingListener>;
    using Scene = std::function<Nodes()>;
    explicit RegionSampler(Scene scene) : scene(std::move(scene)) {}
    bool add(const android::Rect& area, uint64_t stop, const Listener& listener);
    void remove(const Listener& listener);
    // The scene changed. Sampling follows, ten times a second at most.
    void invalidate();
    std::vector<android::gui::RegionSamplingDescriptor> list();

  private:
    struct Region {
        android::Rect area;
        uint64_t stop = 0;
        Listener listener;
        float last = -1;
    };
    const Scene scene;
    std::mutex lock;
    std::condition_variable changed;
    std::vector<Region> regions;
    bool dirty = false;
    std::thread worker; // lives as long as the service

    void run();
};

// Median luma of the part of a scene that is drawn below the stop layer.
std::optional<float> sampleLuma(const Nodes& nodes, const android::Rect& area, uint64_t stop);
