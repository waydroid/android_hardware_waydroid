#pragma once
#include "layers.h"
#include <gui/LayerState.h>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

// A virtual display: draws one layer stack into a client's surface.
class Output {
  public:
    using Scene = std::function<Nodes()>;
    Output(std::string name, bool secure, Scene scene);
    ~Output();
    void set(const android::DisplayState& change);
    void invalidate();

    struct State {
        uint32_t stack = UINT32_MAX;
        bool receivesInput = false;
        extent size{};
        android::Rect source, target;
        android::ui::Rotation orientation = android::ui::ROTATION_0;
        // Of the layer stack space this display shows.
        extent area() const;
        android::ui::Transform projection() const;
    };
    State state();
    std::string describe();

  private:
    const std::string name;
    const bool secure;
    const Scene scene;
    std::mutex lock;
    std::condition_variable changed;
    State current;
    android::sp<android::IGraphicBufferProducer> producer;
    bool dirty = false, quit = false;
    uint64_t frames = 0;
    std::thread worker;

    void run();
};

// Moves a plane into another space, given the way there.
void project(Plane& plane, const android::ui::Transform& to);
