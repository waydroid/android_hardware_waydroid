#pragma once
#include <ui/GraphicBuffer.h>
#include <ui/GraphicTypes.h>
#include <memory>
#include <vector>
extern "C" {
#include "scene.h"
}

struct Pixels {
    extent size;
    std::vector<uint8_t> bytes;
};

// Both return sRGB. maxNits is the content peak of HDR buffers, 0 if unknown.
bool readTexture(android::GraphicBuffer& buffer, Pixels& pixels,
                 android::ui::Dataspace dataspace = android::ui::Dataspace::UNKNOWN,
                 float maxNits = 0);
bool readableYuv(const android::GraphicBuffer& buffer);
android::status_t readPixels(const android::sp<android::GraphicBuffer>& buffer,
                             std::shared_ptr<Pixels>& destination,
                             android::ui::Dataspace dataspace = android::ui::Dataspace::UNKNOWN,
                             float maxNits = 0);
image* snapshot(const std::shared_ptr<Pixels>& pixels);
