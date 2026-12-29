#pragma once
#include <math/mat3.h>
#include <ui/GraphicTypes.h>
#include <optional>
#include <vector>

// How to bring a layer's colours to the sRGB output. Absent for content that
// already matches, including the SDR video spaces the YUV conversion handles.
struct Conversion {
    enum Transfer { Srgb = 1, Linear, Pq, Hlg, Gamma } transfer;
    float gamma = 0;
    float maxNits = 0; // content peak, for HDR transfers
    android::mat3 gamut;
};

std::optional<Conversion> conversionFor(android::ui::Dataspace dataspace, float maxNits);
// Tone maps to SDR white at 203 nits. Only highlights change, as with the stock
// local tone mapper.
float toneMap(float nits, float maxNits);
// Premultiplied RGBA8888.
void convertPixels(std::vector<uint8_t>& rgba, const Conversion& conversion);
