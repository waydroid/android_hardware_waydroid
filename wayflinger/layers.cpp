#include "layers.h"
#include <algorithm>
#include <cmath>
#include <utility>

using namespace android;

Node* findNode(Nodes& nodes, const sp<IBinder>& handle) {
    for (auto& node : nodes)
        if (handle && node.handle.promote() == handle) return &node;
    return nullptr;
}

namespace {

using ui::Transform;

std::optional<ui::Size> bufferSize(const Node& node) {
    if (node.attachment) {
        const auto& buffer = node.attachment->buffer;
        return ui::Size(buffer->getWidth(), buffer->getHeight());
    }
    if (!node.pixels) return std::nullopt;
    return ui::Size(node.pixels->size.width, node.pixels->size.height);
}

FloatRect viewport(extent size) {
    return {0, 0, float(size.width), float(size.height)};
}

Transform localTransform(const Node& node) {
    const auto& frame = node.destination;
    if (node.ignoreDestination || frame.isEmpty()) return node.transform;
    Transform transform;
    if (auto size = contentSize(node))
        transform.set(float(frame.width()) / size->width, 0, 0, float(frame.height()) / size->height);
    transform.set(std::max(0, frame.left), std::max(0, frame.top));
    return transform;
}

FloatRect localBounds(const Node& node) {
    const auto& l = node.state;
    auto size = contentSize(node);
    FloatRect bounds = size ? Rect(*size).toFloatRect() : Rect::INVALID_RECT.toFloatRect();
    if (!l.cropped) return bounds;
    auto crop = Rect(l.left, l.top, l.right, l.bottom).toFloatRect();
    return size ? bounds.intersect(crop) : crop;
}

uint32_t solid(const vec4& color, const mat4& tint) {
    auto c = tint * vec4(color.r, color.g, color.b, 1);
    auto channel = [](float v) { return uint32_t(std::lround(255 * std::clamp(v, 0.f, 1.f))); };
    return channel(c.r) << 16 | channel(c.g) << 8 | channel(c.b);
}

bool valid(const Transform& t) {
    return std::isfinite(t.det()) && std::abs(t.det()) > 1e-8f &&
            std::abs(t.tx()) < 1e7f && std::abs(t.ty()) < 1e7f &&
            t.getScaleX() < 1e5f && t.getScaleY() < 1e5f;
}

uint32_t shownTransform(const Node& node) {
    if (!node.panelTurn) return node.bufferTransform;
    return (Transform(node.panelTurn).inverse() * Transform(node.bufferTransform)).getOrientation();
}

}  // namespace

std::optional<ui::Size> contentSize(const Node& node) {
    auto size = bufferSize(node);
    if (size && (shownTransform(node) & Transform::ROT_90)) std::swap(size->width, size->height);
    return size;
}

void updatePanelTurns(Nodes& nodes) {
    for (auto& node : nodes) {
        node.panelTurn = 0;
        if (!node.fixedToPanel) continue;
        for (const Node* at = &node; at;) {
            if (at->turn) node.panelTurn = *at->turn;
            auto parent = std::find_if(nodes.begin(), nodes.end(), [&](const Node& other) {
                return other.state.id == at->state.parent;
            });
            at = parent == nodes.end() || &*parent == at ? nullptr : &*parent;
        }
    }
}

LayerTree::LayerTree(const Nodes& nodes, extent display, const std::map<uint64_t, extent>& areas,
                     uint32_t layerStack)
      : displayId(int32_t(layerStack)) {
    std::vector<const Node*> sorted;
    std::map<uint64_t, const Node*> byId;
    for (const auto& node : nodes) {
        sorted.push_back(&node);
        byId[node.state.id] = &node;
    }
    std::sort(sorted.begin(), sorted.end(), [](const Node* a, const Node* b) {
        return a->state.z != b->state.z ? a->state.z < b->state.z : a->state.id < b->state.id;
    });
    std::multimap<uint64_t, const Node*> children, stack;
    for (auto node : sorted) {
        children.emplace(node->state.parent, node);
        stack.emplace(node->relative ? node->relative : node->state.parent, node);
    }

    constexpr uint64_t instanceStep = 1ull << 32;
    uint64_t instances = 0;
    // The copies made by each mirror, in drawing order.
    std::multimap<uint64_t, std::pair<const Node*, uint64_t>> copies;
    std::set<const Node*> mirroring;

    auto place = [&](auto& recurse, const Node& node, uint64_t instance, const Entry& outer,
                     bool copied) -> void {
        const auto& l = node.state;
        if ((node.detached && !copied) || l.hidden || l.transparency == 255) return;
        if (node.cursor && !instance && layerStack == ui::DEFAULT_LAYER_STACK.id) return;
        Entry p = outer;
        p.node = &node;
        p.key = instance | l.id;
        p.outer = outer.bounds;
        p.outerClips = outer.clips.size();
        p.tint = outer.tint * node.tint;
        p.dropInput |= node.dropInput;
        if (node.stretch.hasEffect()) p.stretch = node.stretch;
        if (node.extend) p.extend = node.extend;
        p.opacity *= (255 - l.transparency) / 255.f;
        if (node.trust != gui::TrustedOverlay::UNSET)
            p.trusted = node.trust == gui::TrustedOverlay::ENABLED;
        if (auto area = areas.find(l.id); !instance && area != areas.end()) {
            // A card has its own viewport, independent of the display's crop.
            p.bounds = viewport(area->second);
            p.transform.reset();
            p.clips.clear();
            p.outer = p.bounds;
            p.outerClips = 0;
        } else {
            // A copy of a layer keeps the mirror's place, not the original's.
            if (!copied) p.transform = outer.transform * localTransform(node);
            if (!valid(p.transform)) return;
            auto bounds = localBounds(node);
            if (bounds.isValid()) {
                p.bounds = p.bounds.intersect(p.transform.transform(bounds));
                if (p.bounds.isEmpty()) p.extend = 0;
                // The extended edges reach as far as the parent allows.
                if (p.extend & LEFT) p.bounds.left = p.outer.left;
                if (p.extend & RIGHT) p.bounds.right = p.outer.right;
                if (p.extend & TOP) p.bounds.top = p.outer.top;
                if (p.extend & BOTTOM) p.bounds.bottom = p.outer.bottom;
                if (p.extend) bounds = p.transform.inverse().transform(p.bounds);
                if (!p.transform.preserveRects() || !node.corners.isEmpty())
                    p.clips.push_back({bounds, p.transform.inverse(), node.corners});
            }
        }
        // An invisible layer can still have others stacked relative to it.
        const auto& current = entries.emplace(p.key, std::move(p)).first->second;
        auto [begin, end] = children.equal_range(l.id);
        for (auto it = begin; it != end; ++it) recurse(recurse, *it->second, instance, current, false);

        // A mirror inside its own source would repeat forever.
        if ((!node.mirror && !node.mirrorStack) || instances >= 64 || !mirroring.insert(&node).second)
            return;
        const uint64_t next = ++instances * instanceStep;
        auto copy = [&](const Node& source, bool detached) {
            // A root placed relative to another layer is drawn there.
            if (detached || !source.relative) copies.emplace(current.key, std::pair(&source, next));
            recurse(recurse, source, next, current, detached);
        };
        if (auto source = byId.find(node.mirror); source != byId.end()) copy(*source->second, true);
        else if (node.mirrorStack)
            for (auto [it, last] = children.equal_range(0); it != last; ++it)
                if (it->second->stack == *node.mirrorStack && it->second != &node) copy(*it->second, false);
        mirroring.erase(&node);
    };
    Entry screen;
    screen.bounds = viewport(display);
    for (auto [it, end] = children.equal_range(0); it != end; ++it)
        if (it->second->stack == layerStack) place(place, *it->second, 0, screen, false);

    // Every layer has one stacking parent. Broken or cyclic links are unreachable.
    uint64_t stop = 0;
    auto visit = [&](auto& recurse, const Node* node, uint64_t instance, uint64_t root) -> void {
        const uint64_t id = node->state.id;
        if (stop && id == stop) stop = UINT64_MAX;
        auto current = entries.find(instance | id);
        if (stop == UINT64_MAX || current == entries.end()) return;
        if (!instance && areas.count(id)) root = id;
        auto [it, end] = stack.equal_range(id);
        for (; it != end && it->second->state.z < 0; ++it) recurse(recurse, it->second, instance, root);
        if (stop == UINT64_MAX) return;
        current->second.root = root;
        ordered.push_back(&current->second);
        for (; it != end; ++it) recurse(recurse, it->second, instance, root);
        auto [copy, last] = copies.equal_range(current->first);
        if (copy == last) return;
        const auto outer = std::exchange(stop, node->mirrorStop);
        for (; copy != last; ++copy) recurse(recurse, copy->second.first, copy->second.second, root);
        stop = outer;
    };
    for (auto [it, end] = stack.equal_range(0); it != end; ++it)
        if (it->second->stack == layerStack) visit(visit, it->second, 0, 0);
}

std::set<uint64_t> covered(const Nodes& nodes, bool Node::*flag) {
    std::map<uint64_t, const Node*> byId;
    for (const auto& node : nodes) byId[node.state.id] = &node;
    std::set<uint64_t> found;
    for (const auto& node : nodes) {
        size_t depth = 0;
        for (const Node* n = &node; n && depth++ <= nodes.size();) {
            if (n->*flag) {
                found.insert(node.state.id);
                break;
            }
            auto parent = byId.find(n->state.parent);
            n = parent == byId.end() ? nullptr : parent->second;
        }
    }
    return found;
}

void redact(DirectWindow& window, const Nodes& nodes, bool showSecure) {
    const auto skipped = covered(nodes, &Node::skipScreenshot);
    std::erase_if(window.planes, [&](const Plane& p) { return skipped.count(layerOf(p.id)); });
    if (showSecure) return;
    const auto secure = covered(nodes, &Node::secure);
    for (auto& plane : window.planes) {
        if (!secure.count(layerOf(plane.id))) continue;
        plane.attachment.reset();
        plane.pixels.reset();
        plane.effect.reset();
        plane.color = 0;
    }
}

ShadowSettings& globalShadow() {
    static ShadowSettings settings;
    return settings;
}

// Stock draws these below the layer, clipped by its parent only.
void LayerTree::addEffects(DirectWindow& window, const Entry& p) const {
    const Node& n = *p.node;
    if (!(n.shadowRadius > 0) && n.boxShadows.boxShadows.empty() && !(n.border.strokeWidth > 0) &&
        n.blurRadius <= 0 && n.blurRegions.empty()) return;
    const auto inverse = p.transform.inverse();
    auto shape = localBounds(n);
    if (!shape.isValid()) shape = inverse.transform(p.bounds);
    if (shape.isEmpty()) return;
    const std::vector<Clip> clips(p.clips.begin(), p.clips.begin() + p.outerClips);
    auto add = [&](Effect effect, float reach) {
        const auto& s = effect.shape;
        auto bounds = p.transform.transform(
                FloatRect(s.left - reach, s.top - reach, s.right + reach, s.bottom + reach));
        bounds = bounds.intersect(p.outer).intersect(viewport(window.size));
        if (bounds.isEmpty() || !(effect.color.a > 0)) return;
        effect.inverse = inverse;
        Plane plane{p.key, {}, {}, bounds, {}, clips, p.opacity, 0, false};
        plane.effect = std::move(effect);
        window.planes.push_back(std::move(plane));
    };
    auto blur = [&](const FloatRect& area, const gui::CornerRadii& corners, float radius, float alpha) {
        add({.kind = Effect::Blur, .shape = area, .corners = corners,
             .sigma = convertBlurUserRadiusToSigma(radius), .zoom = n.blurScale > 0 ? n.blurScale : 1,
             .color = {0, 0, 0, alpha}}, 0);
    };
    if (n.blurRadius > 0) blur(shape, n.corners, n.blurRadius, 1);
    for (const auto& r : n.blurRegions) {
        gui::CornerRadii corners(r.cornerRadiusTL, r.cornerRadiusTR, r.cornerRadiusBL,
                                 r.cornerRadiusBR);
        blur(Rect(r.left, r.top, r.right, r.bottom).toFloatRect().intersect(shape), corners,
             r.blurRadius, r.alpha);
    }
    if (n.shadowRadius > 0) {
        // Skia's ambient and spot shadows, with Gaussian falloff.
        const auto& light = globalShadow();
        const float z = n.shadowRadius / 2;
        add({.kind = Effect::Shadow, .shape = shape, .corners = n.corners,
             .sigma = std::max(z / 4, .5f), .color = light.ambientColor}, z);
        const float height = std::max(light.lightPos.z - z, 1.f);
        const auto source = inverse.transform(window.size.width / 2.f, light.lightPos.y);
        const float grow = z / height;
        FloatRect cast(shape.left + (shape.left - source.x) * grow,
                       shape.top + (shape.top - source.y) * grow,
                       shape.right + (shape.right - source.x) * grow,
                       shape.bottom + (shape.bottom - source.y) * grow);
        const float sigma = std::max(light.lightRadius * grow / 2, .5f);
        add({.kind = Effect::Shadow, .shape = cast, .corners = n.corners, .sigma = sigma,
             .color = light.spotColor}, 3 * sigma);
    }
    auto argb = [](int32_t c) {
        return vec4(((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f,
                    ((c >> 24) & 255) / 255.f);
    };
    for (const auto& s : n.boxShadows.boxShadows) {
        const float grow = s.spreadRadius;
        const float sigma = s.blurRadius / 2;
        add({.kind = Effect::Shadow,
             .shape = {shape.left - grow + s.offsetX, shape.top - grow + s.offsetY,
                       shape.right + grow + s.offsetX, shape.bottom + grow + s.offsetY},
             .corners = n.corners, .sigma = sigma, .hollow = true, .hole = shape,
             .color = argb(s.color)}, 3 * sigma + 1);
    }
    if (n.border.strokeWidth > 0)
        add({.kind = Effect::Border, .shape = shape, .corners = n.corners,
             .stroke = n.border.strokeWidth, .color = argb(n.border.color)}, n.border.strokeWidth + 1);
}

void LayerTree::gather(DirectWindow& window, uint64_t root) const {
    for (const auto* p : ordered) {
        if (p->root != root) continue;
        const Node& n = *p->node;
        addEffects(window, *p);
        const auto visible = p->bounds.intersect(viewport(window.size));
        if (visible.isEmpty()) continue;
        if (root && n.input && n.input->token && n.input->applicationInfo.token &&
            n.input->layoutParamsType < gui::WindowInfo::Type::FIRST_SYSTEM_WINDOW &&
            !n.input->inputConfig.test(gui::WindowInfo::InputConfig::NOT_VISIBLE))
            window.application = n.input->applicationInfo.token;
        Transform sample;
        const auto size = bufferSize(n);
        // No host can show a protected buffer it was not allowed to read.
        const bool blocked = n.attachment &&
                (n.attachment->buffer->getUsage() & GraphicBuffer::USAGE_PROTECTED);
        if (size && n.background && n.background->a > 0) {
            const auto& c = *n.background;
            window.planes.push_back({backgroundPlane | p->key, {}, {}, visible, {}, p->clips,
                                     p->opacity * std::min(c.a, 1.f), solid(c, p->tint), false});
        }
        if (size && !blocked) {
            Rect source(*size);
            if (!n.bufferCrop.isEmpty() && !source.intersect(n.bufferCrop, &source)) continue;
            auto local = *contentSize(n);
            Transform rotation(shownTransform(n), local.width, local.height);
            Transform crop;
            crop.set(float(source.width()) / size->width, 0, 0, float(source.height()) / size->height);
            crop.set(source.left, source.top);
            sample = crop * rotation.inverse() * p->transform.inverse();
        } else if (!n.color && !blocked) {
            continue;
        }
        Plane plane{p->key, blocked ? nullptr : n.attachment, n.pixels, visible, sample, p->clips,
                    p->opacity, blocked ? 0 : n.color.value_or(0), n.opaque, n.dataspace, n.maxNits};
        if (size && !blocked) plane.tint = p->tint;
        else if (p->tint != mat4{})
            plane.color = solid(vec4(((plane.color >> 16) & 255) / 255.f,
                                     ((plane.color >> 8) & 255) / 255.f,
                                     (plane.color & 255) / 255.f, 1), p->tint);
        if (size && !blocked && (p->stretch.hasEffect() || p->extend)) {
            plane.local = p->transform.inverse();
            plane.stretch = p->stretch;
            if (p->extend) plane.edge = localBounds(n);
        }
        window.planes.push_back(std::move(plane));
    }
}

std::vector<gui::WindowInfo> LayerTree::inputWindows() const {
    using Config = gui::WindowInfo::InputConfig;
    std::vector<gui::WindowInfo> windows;
    for (auto it = ordered.rbegin(); it != ordered.rend(); ++it) {
        const auto& p = **it;
        const auto& n = *p.node;
        // A mirrored window takes input at its original place only.
        if (!n.input || !n.input->token || p.key != n.state.id || p.bounds.isEmpty()) continue;
        auto info = *n.input;
        if (!p.trusted && (info.isSpy() || info.interceptsStylus() ||
                           info.inputConfig.test(Config::DO_NOT_PILFER))) continue;
        info.setInputConfig(Config::TRUSTED_OVERLAY, p.trusted);
        if (p.dropInput) info.setInputConfig(Config::DROP_INPUT, true);
        info.id = n.state.id;
        info.alpha = p.opacity;
        info.displayId = displayId;
        auto bounds = localBounds(n);
        auto layerToScreen = p.transform;
        if (auto size = contentSize(n)) {
            info.contentSize = *size;
            // Buffer scaling is already included in the bounds WMS uses for input.
            auto parent = entries.find(n.state.parent);
            layerToScreen = parent == entries.end() ? Transform{} : parent->second.transform;
            bounds = localTransform(n).transform(bounds);
        }
        if (!bounds.isValid()) bounds = {};
        float inset = std::max(0, info.surfaceInset);
        float dx = std::min(inset, bounds.getWidth() / 2);
        float dy = std::min(inset, bounds.getHeight() / 2);
        bounds.left += dx;
        bounds.right -= dx;
        bounds.top += dy;
        bounds.bottom -= dy;
        Transform offset;
        offset.set(bounds.left, bounds.top);
        auto toScreen = layerToScreen * offset;
        info.transform = toScreen.inverse();
        info.frame = Rect(layerToScreen.transform(bounds).intersect(p.bounds));
        info.touchableRegion = toScreen.transform(info.touchableRegion);
        Rect crop(p.bounds);
        if (auto handle = info.touchableRegionCropHandle.promote()) {
            for (const auto& [id, e] : entries) {
                if (e.node->handle.promote() != handle) continue;
                crop = Rect(e.bounds);
                info.touchableRegion = info.touchableRegion.intersect(crop);
                break;
            }
        }
        if (info.replaceTouchableRegionWithCrop) info.touchableRegion = Region(crop);
        windows.push_back(std::move(info));
    }
    return windows;
}
