#pragma once
#include "direct.h"

// Composes a whole card into an XRGB8888 buffer on the readback thread.
bool compose(const std::vector<Plane>& planes, extent size, uint32_t* output,
             const android::mat4& colorMatrix = {});
bool composeGles(const std::vector<Plane>& planes, extent size,
                 android::sp<android::GraphicBuffer>& output, const android::mat4& colorMatrix = {});
// Like compose, with effects. False when GLES cannot draw these planes.
bool composeOnGpu(const std::vector<Plane>& planes, extent size, uint32_t* output);
void applyColorMatrix(uint32_t* pixels, extent size, const android::mat4& matrix);
