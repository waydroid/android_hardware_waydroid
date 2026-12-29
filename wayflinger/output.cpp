#include "output.h"
#include "compose.h"
#include <android/log.h>
#include <gui/Surface.h>
#include <utils/Timers.h>
#include <algorithm>
#include <chrono>
#include <utility>

using namespace android;
using namespace std::chrono_literals;
using ui::Transform;

namespace {

extent swapped(extent size, ui::Rotation orientation) {
    if (orientation == ui::ROTATION_90 || orientation == ui::ROTATION_270)
        std::swap(size.width, size.height);
    return size;
}

bool usable(const Rect& r) {
    return r.isValid() && !r.isEmpty() && r.left > -8192 && r.top > -8192 && r.right <= 8192 &&
            r.bottom <= 8192;
}

// The client end of the surface. Used by one worker only.
class Sink {
    sp<Surface> surface;
    ANativeWindow* window = nullptr;
    extent size{};
    bool cpu = false;

    static void copyRow(const uint32_t* from, uint8_t* to, int width) {
        for (int x = 0; x < width; ++x, to += 4) {
            to[0] = from[x] >> 16;
            to[1] = from[x] >> 8;
            to[2] = from[x];
            to[3] = 255;
        }
    }

    status_t draw(const std::vector<Plane>& planes, sp<GraphicBuffer>& buffer) {
        if (!cpu) return composeGles(planes, size, buffer) ? OK : INVALID_OPERATION;
        std::vector<uint32_t> pixels(size_t(size.width) * size.height);
        void* data = nullptr;
        if (!compose(planes, size, pixels.data())) return INVALID_OPERATION;
        auto status = buffer->lock(GraphicBuffer::USAGE_SW_WRITE_OFTEN, &data);
        if (status != OK) return status;
        for (int y = 0; y < size.height; ++y)
            copyRow(&pixels[size_t(y) * size.width],
                    static_cast<uint8_t*>(data) + size_t(y) * buffer->getStride() * 4, size.width);
        return buffer->unlock();
    }

    void configure() {
        uint64_t usage = GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE;
        if (cpu) usage |= GRALLOC_USAGE_SW_WRITE_OFTEN;
        native_window_set_usage(window, usage);
        native_window_set_buffers_format(window, PIXEL_FORMAT_RGBA_8888);
        native_window_set_buffers_dimensions(window, size.width, size.height);
        native_window_set_buffers_data_space(window, HAL_DATASPACE_V0_SRGB);
    }

  public:
    ~Sink() { reset(nullptr); }

    void reset(const sp<IGraphicBufferProducer>& producer) {
        if (surface) native_window_api_disconnect(window, NATIVE_WINDOW_API_EGL);
        surface.clear();
        size = {};
        if (!producer) return;
        surface = sp<Surface>::make(producer, false);
        window = surface.get();
        if (native_window_api_connect(window, NATIVE_WINDOW_API_EGL) != OK) surface.clear();
        // A consumer that stops reading only costs us frames.
        else surface->setDequeueTimeout(ms2ns(100));
    }

    bool connected() const { return surface != nullptr; }

    extent defaultSize() const {
        extent size{};
        window->query(window, NATIVE_WINDOW_DEFAULT_WIDTH, &size.width);
        window->query(window, NATIVE_WINDOW_DEFAULT_HEIGHT, &size.height);
        return size;
    }

    status_t present(const std::vector<Plane>& planes, extent wanted) {
        if (wanted.width != size.width || wanted.height != size.height) {
            size = wanted;
            configure();
        }
        ANativeWindowBuffer* next = nullptr;
        int fd = -1;
        status_t status = window->dequeueBuffer(window, &next, &fd);
        if (status != OK) return status;
        auto fence = sp<Fence>::make(fd);
        auto buffer = sp<GraphicBuffer>(GraphicBuffer::from(next));
        fence->wait(100);
        status = draw(planes, buffer);
        if (status != OK) {
            window->cancelBuffer(window, next, -1);
            if (cpu) return status;
            cpu = true;
            configure();
            return WOULD_BLOCK;
        }
        native_window_set_buffers_timestamp(window, systemTime());
        return window->queueBuffer(window, next, -1);
    }
};

}  // namespace

void project(Plane& plane, const Transform& to) {
    const auto from = to.inverse();
    plane.bounds = to.transform(plane.bounds);
    plane.sample = plane.sample * from;
    plane.local = plane.local * from;
    for (auto& clip : plane.clips) clip.inverse = clip.inverse * from;
    if (plane.effect) plane.effect->inverse = plane.effect->inverse * from;
}

extent Output::State::area() const {
    if (usable(source)) return {source.right, source.bottom};
    return swapped(size, orientation);
}

Transform Output::State::projection() const {
    const auto oriented = swapped(size, orientation);
    const Rect whole(oriented.width, oriented.height);
    const Rect from = usable(source) ? source : whole, onto = usable(target) ? target : whole;
    Transform origin, scale, place;
    origin.set(-from.left, -from.top);
    scale.set(float(onto.width()) / from.width(), 0, 0, float(onto.height()) / from.height());
    place.set(onto.left, onto.top);
    return Transform(Transform::toRotationFlags(orientation), oriented.width, oriented.height) *
            place * scale * origin;
}

Output::Output(std::string name, bool secure, Scene scene)
      : name(std::move(name)), secure(secure), scene(std::move(scene)), worker([this] { run(); }) {}

Output::~Output() {
    {
        std::lock_guard guard(lock);
        quit = true;
        changed.notify_one();
    }
    worker.join();
}

void Output::set(const DisplayState& change) {
    std::lock_guard guard(lock);
    if (change.what & DisplayState::eSurfaceChanged) producer = change.surface;
    if (change.what & DisplayState::eLayerStackChanged) current.stack = change.layerStack.id;
    if (change.what & DisplayState::eFlagsChanged) current.receivesInput = change.flags & 1;
    if (change.what & DisplayState::eDisplayProjectionChanged) {
        current.orientation = change.orientation;
        current.source = change.layerStackSpaceRect;
        current.target = change.orientedDisplaySpaceRect;
    }
    if (change.what & DisplayState::eDisplaySizeChanged)
        current.size = {int(std::min(change.width, 8192u)), int(std::min(change.height, 8192u))};
    dirty = true;
    changed.notify_one();
}

void Output::invalidate() {
    std::lock_guard guard(lock);
    if (dirty || !producer) return;
    dirty = true;
    changed.notify_one();
}

Output::State Output::state() {
    std::lock_guard guard(lock);
    return current;
}

std::string Output::describe() {
    std::lock_guard guard(lock);
    char text[256];
    snprintf(text, sizeof(text), "virtual display \"%.80s\" stack=%u size=%dx%d secure=%d surface=%d frames=%llu",
             name.c_str(), current.stack, current.size.width, current.size.height, secure,
             producer != nullptr, (unsigned long long)frames);
    return text;
}

void Output::run() {
    Sink sink;
    sp<IGraphicBufferProducer> connected;
    // The last frame. Weak, so that it never keeps buffers from their producers.
    std::vector<Plane> shown;
    std::vector<std::weak_ptr<Attachment>> buffers;
    extent shownSize{};
    auto next = std::chrono::steady_clock::now();
    std::unique_lock guard(lock);
    for (;;) {
        changed.wait(guard, [&] { return quit || dirty; });
        // At most 60 frames a second, each with the latest scene.
        if (!quit) changed.wait_until(guard, next, [&] { return quit; });
        if (quit) return;
        dirty = false;
        next = std::chrono::steady_clock::now() + 16ms;
        auto surface = producer;
        guard.unlock();
        if (surface != connected) {
            sink.reset(surface);
            connected = surface;
            shown.clear();
            shownSize = {};
        }
        status_t status = OK;
        bool drawn = false;
        if (sink.connected()) {
            const auto fallback = sink.defaultSize();
            guard.lock();
            if (current.size.width <= 0 || current.size.height <= 0) current.size = fallback;
            const auto view = current;
            guard.unlock();
            const auto area = view.area();
            auto nodes = scene();
            DirectWindow window{0, {}, area, {}, {}};
            LayerTree(nodes, area, {}, view.stack).gather(window);
            redact(window, nodes, secure);
            nodes.clear();
            const auto to = view.projection();
            const auto limit = usable(view.source) ? to.transform(view.source.toFloatRect())
                                                   : FloatRect(0, 0, view.size.width, view.size.height);
            for (auto& plane : window.planes) {
                project(plane, to);
                plane.bounds = plane.bounds.intersect(limit).intersect(
                        {0, 0, float(view.size.width), float(view.size.height)});
            }
            std::erase_if(window.planes, [](const Plane& p) { return p.bounds.isEmpty(); });
            auto changedScene = [&] {
                if (window.planes.size() != shown.size()) return true;
                for (size_t i = 0; i < shown.size(); ++i) {
                    Plane plane = window.planes[i];
                    const auto attachment = std::exchange(plane.attachment, nullptr);
                    if (attachment != buffers[i].lock() || !(plane == shown[i])) return true;
                }
                return false;
            };
            const bool resized = shownSize.width != view.size.width || shownSize.height != view.size.height;
            if (view.size.width > 0 && view.size.height > 0 && (resized || changedScene())) {
                status = sink.present(window.planes, view.size);
                drawn = status == OK;
                if (drawn) {
                    shown = std::move(window.planes);
                    buffers.clear();
                    for (auto& plane : shown)
                        buffers.push_back(std::exchange(plane.attachment, nullptr));
                    shownSize = view.size;
                }
            }
        }
        guard.lock();
        if (drawn) ++frames;
        if (status == NO_INIT || status == DEAD_OBJECT) {
            // The consumer is gone. Wait for another surface.
            if (producer == connected) producer.clear();
            __android_log_print(ANDROID_LOG_INFO, "Wayflinger", "%s lost its surface", name.c_str());
        } else if (status != OK) {
            dirty = true;
        }
    }
}
