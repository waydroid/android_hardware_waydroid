#include "compose.h"
#include <algorithm>
#include <cmath>

namespace {

struct Mapping {
    float a, b, x, c, d, y;
    explicit Mapping(const android::ui::Transform& t)
          : a(t[0].x), b(t[1].x), x(t.tx()), c(t[0].y), d(t[1].y), y(t.ty()) {}
    float u(float i, float j) const { return i * a + j * b + x; }
    float v(float i, float j) const { return i * c + j * d + y; }
};

struct Mask {
    Mapping map;
    const Clip& clip;

    bool contains(float x, float y) const {
        const auto& bounds = clip.bounds;
        float u = map.u(x, y) - bounds.left, v = map.v(x, y) - bounds.top;
        float w = bounds.getWidth(), h = bounds.getHeight();
        if (u < 0 || u >= w || v < 0 || v >= h) return false;
        const auto& r = clip.corners;
        const auto& radii = v < h / 2 ? (u < w / 2 ? r.topLeft : r.topRight)
                                      : (u < w / 2 ? r.bottomLeft : r.bottomRight);
        float rx = std::min(radii.x, w / 2), ry = std::min(radii.y, h / 2);
        float dx = rx - std::min(u, w - u), dy = ry - std::min(v, h - v);
        if (dx <= 0 || dy <= 0) return true;
        dx /= rx;
        dy /= ry;
        return dx * dx + dy * dy <= 1;
    }
};

uint32_t blend(uint32_t dst, unsigned r, unsigned g, unsigned b, unsigned a, unsigned opacity) {
    if (a == 255 && opacity == 255) return 0xff000000 | r << 16 | g << 8 | b;
    unsigned inv = 255 - (a * opacity + 127) / 255;
    auto channel = [&](unsigned value, int shift) {
        unsigned sum = value * opacity + ((dst >> shift) & 255) * inv;
        return std::min(255u, (sum + 127) / 255) << shift;
    };
    return 0xff000000 | channel(r, 16) | channel(g, 8) | channel(b, 0);
}

// Premultiplied RGBA
void tintPixels(std::vector<uint8_t>& bytes, const android::mat4& matrix) {
    for (size_t i = 0; i + 3 < bytes.size(); i += 4) {
        auto* p = &bytes[i];
        const float alpha = p[3];
        if (!alpha) continue;
        auto color = matrix * android::float4(p[0] / alpha, p[1] / alpha, p[2] / alpha, 1.f);
        for (int n = 0; n < 3; ++n)
            p[n] = std::lround(alpha * std::clamp(color[n], 0.f, 1.f));
    }
}

}  // namespace

void applyColorMatrix(uint32_t* pixels, extent size, const android::mat4& matrix) {
    if (matrix == android::mat4{}) return;
    auto byte = [](float channel) {
        return uint32_t(std::lround(255 * std::clamp(channel, 0.f, 1.f)));
    };
    for (int i = 0; i < size.width * size.height; i++) {
        uint32_t p = pixels[i];
        auto color = matrix * android::float4(((p >> 16) & 255) / 255.f,
                                              ((p >> 8) & 255) / 255.f, (p & 255) / 255.f, 1.f);
        pixels[i] = 0xff000000 | byte(color.r) << 16 | byte(color.g) << 8 | byte(color.b);
    }
}

bool compose(const std::vector<Plane>& planes, extent size, uint32_t* output,
             const android::mat4& colorMatrix) {
    std::fill_n(output, size_t(size.width) * size.height, 0xff000000);
    for (const auto& plane : planes) {
        if (plane.effect) continue; // decoration, drawn by GLES only
        auto image = plane.pixels;
        if (plane.attachment &&
            readPixels(plane.attachment->buffer, image, plane.dataspace,
                       plane.maxNits) != android::OK)
            return false;
        if (image && plane.tinted()) {
            auto tinted = std::make_shared<Pixels>(*image);
            tintPixels(tinted->bytes, plane.tint);
            image = std::move(tinted);
        }
        const auto& b = plane.bounds;
        auto edge = [](float n, int limit) { return std::clamp(int(std::ceil(n - .5f)), 0, limit); };
        const int left = edge(b.left, size.width), right = edge(b.right, size.width);
        const int top = edge(b.top, size.height), bottom = edge(b.bottom, size.height);
        unsigned opacity = std::lround(plane.opacity * 255);
        Mapping sample(plane.sample);
        std::vector<Mask> masks;
        for (const auto& clip : plane.clips) masks.push_back({Mapping(clip.inverse), clip});
        for (int y = top; y < bottom; y++) {
            for (int x = left; x < right; x++) {
                float i = x + .5f, j = y + .5f;
                if (std::any_of(masks.begin(), masks.end(),
                                [&](const Mask& mask) { return !mask.contains(i, j); })) continue;
                auto& dest = output[y * size.width + x];
                if (!image) {
                    const auto color = plane.color;
                    dest = blend(dest, color >> 16, (color >> 8) & 255, color & 255, 255, opacity);
                    continue;
                }
                const auto [w, h] = image->size;
                float u = sample.u(i, j), v = sample.v(i, j);
                if (!(u >= 0 && u < w && v >= 0 && v < h)) continue;
                auto src = image->bytes.data() + (int(v) * w + int(u)) * 4;
                dest = blend(dest, src[0], src[1], src[2], plane.opaque ? 255 : src[3], opacity);
            }
        }
    }
    applyColorMatrix(output, size, colorMatrix);
    return true;
}

bool composeOnGpu(const std::vector<Plane>& planes, extent size, uint32_t* output) {
    android::sp<android::GraphicBuffer> frame;
    std::shared_ptr<Pixels> pixels;
    if (!composeGles(planes, size, frame) || readPixels(frame, pixels) != android::OK) return false;
    const auto* p = pixels->bytes.data();
    for (int i = 0; i < size.width * size.height; ++i, p += 4)
        output[i] = 0xff000000 | p[0] << 16 | p[1] << 8 | p[2];
    return true;
}
