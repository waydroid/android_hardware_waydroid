#include "capture.h"
#include "compose.h"
#include "output.h"
#include <algorithm>
#include <cmath>
#include <set>

using namespace android;

// The target becomes a temporary card root, so LayerTree places its subtree in
// layer space. Resolve inherited capture policy before detaching the root.
gui::ScreenCaptureResults captureSnapshot(
        Nodes nodes, extent display, const std::map<uint64_t, extent>& areas,
        const sp<IBinder>& handle, bool childrenOnly,
        const gui::CaptureArgs& args, extent output) {
    gui::ScreenCaptureResults results;
    auto fail = [&](status_t status) {
        results.fenceResult = base::unexpected(status);
        return results;
    };
    auto target = findNode(nodes, handle);
    if (!target) return fail(NAME_NOT_FOUND);
    const uint64_t root = target->state.id;
    std::set<uint64_t> excluded;
    for (const auto& excludedHandle : args.excludeHandles) {
        auto node = findNode(nodes, excludedHandle);
        if (!node) return fail(NAME_NOT_FOUND);
        excluded.insert(node->state.id);
    }

    Rect crop(args.sourceCrop.left, args.sourceCrop.top, args.sourceCrop.right,
              args.sourceCrop.bottom);
    if (crop.left < -8192 || crop.top < -8192 || crop.right > 8192 || crop.bottom > 8192 ||
        output.width < 0 || output.height < 0) return fail(BAD_VALUE);
    extent area = display;
    if (crop.isValid() && !crop.isEmpty()) {
        area = {crop.right, crop.bottom};
    } else {
        if (auto it = areas.find(root); it != areas.end())
            area = it->second;
        else if (target->state.cropped && target->state.right > 0 && target->state.bottom > 0)
            area = {target->state.right, target->state.bottom};
        else if (auto size = contentSize(*target))
            area = {size->width, size->height};
        crop = Rect(area.width, area.height);
    }
    if (area.width <= 0 || area.height <= 0 || area.width > 8192 || area.height > 8192)
        return fail(BAD_VALUE);

    std::map<uint64_t, const Node*> byId;
    for (const auto& node : nodes) byId[node.state.id] = &node;
    std::set<uint64_t> secure;
    for (const auto& node : nodes) {
        size_t depth = 0;
        for (const Node* n = &node; n; ) {
            if (++depth > nodes.size()) return fail(BAD_VALUE);
            if (n->secure) secure.insert(node.state.id);
            if (n->skipScreenshot || excluded.count(n->state.id)) {
                excluded.insert(node.state.id);
                break;
            }
            auto parent = byId.find(n->state.parent);
            n = parent == byId.end() ? nullptr : parent->second;
        }
    }
    for (auto& node : nodes) {
        if (node.state.id == root) {
            node.state.parent = 0;
            node.state.hidden = false;
            node.state.transparency = 0;
            node.detached = false;
            node.stack = ui::DEFAULT_LAYER_STACK.id;
            node.relative = 0;
        }
        if (excluded.count(node.state.id)) node.state.hidden = true;
    }

    DirectWindow window{0, {}, area, {}, {}};
    LayerTree(nodes, display, {{root, area}}).gather(window, root);

    float sx = output.width ? float(output.width) / crop.width() : args.frameScaleX;
    float sy = output.height ? float(output.height) / crop.height() : args.frameScaleY;
    if (!(sx > 0 && sy > 0 && crop.width() * sx <= 8192 && crop.height() * sy <= 8192))
        return fail(BAD_VALUE);
    const int width = std::lround(crop.width() * sx), height = std::lround(crop.height() * sy);
    if (width < 1 || height < 1 || width > 8192 || height > 8192) return fail(BAD_VALUE);
    ui::Transform toLayer;
    toLayer.set(1 / sx, 0, 0, 1 / sy);
    toLayer.set(crop.left, crop.top);
    auto fromLayer = toLayer.inverse();
    std::vector<Plane> planes;
    for (auto& plane : window.planes) {
        const auto layer = layerOf(plane.id);
        if (childrenOnly && layer == root) continue;
        if (args.uid != gui::CaptureArgs::UNSET_UID && byId.at(layer)->uid != uid_t(args.uid))
            continue;
        plane.bounds = plane.bounds.intersect(crop.toFloatRect());
        if (plane.bounds.isEmpty()) continue;
        if (secure.count(layer)) {
            if (args.secureLayerMode == gui::SecureLayerMode::Error) return fail(PERMISSION_DENIED);
            if (args.secureLayerMode == gui::SecureLayerMode::Capture) {
                results.capturedSecureLayers = true;
            } else {
                plane.attachment.reset();
                plane.pixels.reset();
                plane.color = 0;
                plane.opacity = 1;
            }
        }
        project(plane, fromLayer);
        planes.push_back(std::move(plane));
    }

    // As in stock: WM's snapshot persister locks the buffer for CPU reads.
    auto buffer = sp<GraphicBuffer>::make(width, height, PIXEL_FORMAT_RGBA_8888, 1,
                                          GRALLOC_USAGE_HW_COMPOSER | GRALLOC_USAGE_HW_RENDER |
                                                  GRALLOC_USAGE_HW_TEXTURE |
                                                  GRALLOC_USAGE_SW_READ_OFTEN |
                                                  GRALLOC_USAGE_SW_WRITE_OFTEN,
                                          "screenshot");
    if (buffer->initCheck() != OK) return fail(NO_MEMORY);
    results.buffer = buffer;
    // WM holds its lock while it waits for this, for example on every turn.
    if (composeGles(planes, {width, height}, buffer)) return results;
    results.buffer.clear();
    std::vector<uint32_t> pixels(size_t(width) * height);
    if (!compose(planes, {width, height}, pixels.data())) return fail(UNKNOWN_ERROR);
    void* dest = nullptr;
    if (buffer->lock(GraphicBuffer::USAGE_SW_WRITE_OFTEN, &dest)) return fail(NO_MEMORY);
    for (int y = 0; y < height; ++y) {
        auto row = static_cast<uint8_t*>(dest) + size_t(y) * buffer->getStride() * 4;
        for (int x = 0; x < width; ++x) {
            uint32_t p = pixels[size_t(y) * width + x];
            row[x * 4] = p >> 16;
            row[x * 4 + 1] = p >> 8;
            row[x * 4 + 2] = p;
            row[x * 4 + 3] = 255;
        }
    }
    buffer->unlock();
    results.buffer = buffer;
    return results;
}
