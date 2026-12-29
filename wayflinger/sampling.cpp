#include "sampling.h"
#include "compose.h"
#include "output.h"
#include <algorithm>
#include <chrono>
#include <cmath>

using namespace android;
using namespace std::chrono_literals;

std::optional<float> sampleLuma(const Nodes& nodes, const Rect& area, uint64_t stop) {
    // Enough points for a median, whatever the size of the region.
    const extent size{std::min(area.width(), 48), std::min(area.height(), 16)};
    DirectWindow window{0, {}, {area.right, area.bottom}, {}, {}};
    LayerTree(nodes, window.size, {}).gather(window);
    if (stop) {
        std::map<uint64_t, uint64_t> parents;
        for (const auto& node : nodes) parents[node.state.id] = node.state.parent;
        auto above = [&](const Plane& plane) {
            size_t depth = 0;
            for (auto id = layerOf(plane.id); id && depth++ < nodes.size(); id = parents[id])
                if (id == stop) return true;
            return false;
        };
        window.planes.erase(std::find_if(window.planes.begin(), window.planes.end(), above),
                            window.planes.end());
    }
    ui::Transform origin, scale;
    origin.set(-area.left, -area.top);
    scale.set(float(size.width) / area.width(), 0, 0, float(size.height) / area.height());
    const FloatRect bounds(0, 0, size.width, size.height);
    for (auto& plane : window.planes) {
        project(plane, scale * origin);
        plane.bounds = plane.bounds.intersect(bounds);
    }
    std::erase_if(window.planes, [](const Plane& p) { return p.bounds.isEmpty(); });

    std::vector<uint32_t> pixels(size_t(size.width) * size.height);
    if (!composeOnGpu(window.planes, size, pixels.data()) &&
        !compose(window.planes, size, pixels.data()))
        return {};
    std::vector<float> luma;
    for (auto p : pixels)
        luma.push_back((.2126f * (p >> 16 & 255) + .7152f * (p >> 8 & 255) + .0722f * (p & 255)) / 255);
    auto middle = luma.begin() + luma.size() / 2;
    std::nth_element(luma.begin(), middle, luma.end());
    return *middle;
}

bool RegionSampler::add(const Rect& area, uint64_t stop, const Listener& listener) {
    if (!listener || !area.isValid() || area.isEmpty() || area.left < 0 || area.top < 0 ||
        area.right > 8192 || area.bottom > 8192)
        return false;
    std::lock_guard guard(lock);
    if (regions.size() >= 64) return false;
    regions.push_back({area, stop, listener});
    dirty = true;
    if (!worker.joinable()) worker = std::thread([this] { run(); });
    changed.notify_one();
    return true;
}

void RegionSampler::remove(const Listener& listener) {
    std::lock_guard guard(lock);
    std::erase_if(regions, [&](const Region& region) {
        return IInterface::asBinder(region.listener) == IInterface::asBinder(listener);
    });
}

void RegionSampler::invalidate() {
    std::lock_guard guard(lock);
    if (dirty || regions.empty()) return;
    dirty = true;
    changed.notify_one();
}

std::vector<gui::RegionSamplingDescriptor> RegionSampler::list() {
    std::lock_guard guard(lock);
    std::vector<gui::RegionSamplingDescriptor> out;
    for (const auto& region : regions) {
        auto& item = out.emplace_back();
        item.area.left = region.area.left;
        item.area.top = region.area.top;
        item.area.right = region.area.right;
        item.area.bottom = region.area.bottom;
        item.stopLayerId = region.stop;
        item.listener = region.listener;
    }
    return out;
}

void RegionSampler::run() {
    std::unique_lock guard(lock);
    for (;;) {
        changed.wait(guard, [&] { return dirty; });
        dirty = false;
        auto current = regions;
        guard.unlock();
        if (!current.empty()) {
            auto nodes = scene();
            for (auto& region : current) {
                auto luma = sampleLuma(nodes, region.area, region.stop);
                if (!luma || std::abs(*luma - region.last) < .005f) continue;
                region.last = *luma;
                if (!region.listener->onSampleCollected(*luma).isOk()) remove(region.listener);
            }
        }
        guard.lock();
        for (auto& region : regions)
            for (const auto& sampled : current)
                if (region.listener == sampled.listener && region.area == sampled.area)
                    region.last = sampled.last;
        // The last change is always sampled, since it leaves "dirty" set.
        guard.unlock();
        std::this_thread::sleep_for(100ms);
        guard.lock();
    }
}
