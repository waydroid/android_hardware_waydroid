#include "color.h"
#include <algorithm>
#include <cmath>

using namespace android;
using D = ui::Dataspace;

namespace {

constexpr float displayNits = 203;

mat3 rows(float a, float b, float c, float d, float e, float f, float g, float h, float i) {
    return mat3(vec3(a, d, g), vec3(b, e, h), vec3(c, f, i));
}

float decode(const Conversion& c, float v) {
    switch (c.transfer) {
        case Conversion::Srgb: return v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f);
        case Conversion::Linear: return v;
        case Conversion::Gamma: return std::pow(v, c.gamma);
        case Conversion::Pq: {
            float p = std::pow(v, 1 / 78.84375f);
            return 10000 * std::pow(std::max(p - .8359375f, 0.f) / (18.8515625f - 18.6875f * p),
                                    1 / .1593017578125f);
        }
        case Conversion::Hlg:
            return v <= .5f ? v * v / 3 : (std::exp((v - .55991073f) / .17883277f) + .28466892f) / 12;
    }
    return v;
}

float encode(float v) {
    return v <= .0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - .055f;
}

}  // namespace

std::optional<Conversion> conversionFor(D dataspace, float maxNits) {
    const int standard = int(dataspace) & int(D::STANDARD_MASK);
    const int transfer = int(dataspace) & int(D::TRANSFER_MASK);
    const bool extended = (int(dataspace) & int(D::RANGE_MASK)) == int(D::RANGE_EXTENDED);
    const bool wide = standard == int(D::STANDARD_BT2020) || standard == int(D::STANDARD_DCI_P3) ||
            standard == int(D::STANDARD_BT2020_CONSTANT_LUMINANCE) ||
            standard == int(D::STANDARD_ADOBE_RGB);
    const bool hdr = transfer == int(D::TRANSFER_ST2084) || transfer == int(D::TRANSFER_HLG);
    // Legacy values below the standard field keep their direct path.
    if (!wide && !hdr && !extended && transfer != int(D::TRANSFER_LINEAR)) return std::nullopt;
    Conversion c{Conversion::Srgb};
    switch (transfer) {
        case int(D::TRANSFER_LINEAR): c.transfer = Conversion::Linear; break;
        case int(D::TRANSFER_ST2084): c.transfer = Conversion::Pq; break;
        case int(D::TRANSFER_HLG): c.transfer = Conversion::Hlg; break;
        case int(D::TRANSFER_GAMMA2_2): c.transfer = Conversion::Gamma, c.gamma = 2.2f; break;
        case int(D::TRANSFER_GAMMA2_6): c.transfer = Conversion::Gamma, c.gamma = 2.6f; break;
        case int(D::TRANSFER_GAMMA2_8): c.transfer = Conversion::Gamma, c.gamma = 2.8f; break;
    }
    if (hdr) c.maxNits = c.transfer == Conversion::Hlg || !(maxNits > 0) ? 1000 : std::min(maxNits, 10000.f);
    if (standard == int(D::STANDARD_DCI_P3))
        c.gamut = rows(1.2249f, -.2249f, 0, -.0420f, 1.0420f, 0, -.0197f, -.0786f, 1.0983f);
    else if (standard == int(D::STANDARD_ADOBE_RGB))
        c.gamut = rows(1.3984f, -.3984f, 0, 0, 1, 0, 0, -.0429f, 1.0429f);
    else if (wide || (hdr && !standard))
        c.gamut = rows(1.6605f, -.5877f, -.0728f, -.1246f, 1.1330f, -.0084f, -.0182f, -.1006f, 1.1188f);
    return c;
}

float toneMap(float nits, float in) {
    constexpr float out = displayNits;
    if (in <= out) return nits;
    constexpr float x1 = out * .75f, y1 = x1;
    const float x2 = x1 + (in - x1) / 2, y2 = y1 + (out - y1) * .75f;
    const float h12 = x2 - x1, h23 = in - x2;
    const float m1 = (y2 - y1) / h12, m3 = (out - y2) / h23, m2 = (m1 + m3) / 2;
    if (nits < x1) return nits;
    if (nits >= in) return out;
    const bool low = nits < x2;
    const float h = low ? h12 : h23, t = (nits - (low ? x1 : x2)) / h, s = 1 - t;
    const float a = low ? y1 : y2, b = low ? y2 : out, ma = low ? m1 : m2, mb = low ? m2 : m3;
    return (a * (1 + 2 * t) + h * ma * t) * s * s + (b * (3 - 2 * t) + h * mb * (t - 1)) * t * t;
}

void convertPixels(std::vector<uint8_t>& rgba, const Conversion& c) {
    float linear[256];
    for (int i = 0; i < 256; ++i) linear[i] = decode(c, i / 255.f);
    static const auto encoded = [] {
        std::vector<uint8_t> table(4097);
        for (int i = 0; i <= 4096; ++i) table[i] = std::lround(255 * encode(i / 4096.f));
        return table;
    }();
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        auto* p = &rgba[i];
        const int alpha = p[3];
        if (!alpha) continue;
        auto straight = [&](int v) { return alpha == 255 ? v : std::min(255, v * 255 / alpha); };
        vec3 color(linear[straight(p[0])], linear[straight(p[1])], linear[straight(p[2])]);
        if (c.maxNits > 0) {
            constexpr vec3 luma(.2627f, .6780f, .0593f);
            // BT.2100 OOTF for a 1000 nit reference display.
            if (c.transfer == Conversion::Hlg)
                color *= 1000 * std::pow(std::max(dot(color, luma), 1e-6f), .2f);
            const float nits = dot(color, luma);
            if (nits > 0) color *= toneMap(nits, c.maxNits) / nits / displayNits;
        }
        color = c.gamut * color;
        for (int n = 0; n < 3; ++n) {
            int v = encoded[int(4096 * std::clamp(color[n], 0.f, 1.f) + .5f)];
            p[n] = alpha == 255 ? v : (v * alpha + 127) / 255;
        }
    }
}
