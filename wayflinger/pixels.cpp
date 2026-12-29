#include "color.h"
#include "pixels.h"
#include <libyuv/convert_argb.h>
#include <algorithm>
using namespace android;

bool readableYuv(const GraphicBuffer& buffer) {
    if (!(buffer.getUsage() & GRALLOC_USAGE_SW_READ_MASK)) return false;
    switch (buffer.getPixelFormat()) {
        case HAL_PIXEL_FORMAT_YCbCr_420_888:
        case HAL_PIXEL_FORMAT_YV12:
        case HAL_PIXEL_FORMAT_YCrCb_420_SP:
        case HAL_PIXEL_FORMAT_YCBCR_P010:
            return true;
        default:
            return false;
    }
}

// Ten bits in the high end of each sample, with interleaved chroma.
static void convertP010(const android_ycbcr& channels, Pixels& pixels, bool wide, bool full) {
    const float kr = wide ? .2627f : .2126f, kb = wide ? .0593f : .0722f, kg = 1 - kr - kb;
    const float scale = full ? 255 / 1023.f : 255 / 876.f, chroma = full ? 255 / 1023.f : 255 / 896.f;
    const int black = full ? 0 : 64;
    const float red = 2 * (1 - kr) * chroma, blue = 2 * (1 - kb) * chroma;
    const float greenRed = red * kr / kg, greenBlue = blue * kb / kg;
    auto sample = [](const void* base, size_t offset) {
        return *reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(base) + offset) >> 6;
    };
    auto [w, h] = pixels.size;
    auto* out = pixels.bytes.data();
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x, out += 4) {
            const size_t at = channels.cstride * (y / 2) + channels.chroma_step * (x / 2);
            const float luma = (sample(channels.y, channels.ystride * y + x * 2) - black) * scale;
            const int cb = sample(channels.cb, at) - 512, cr = sample(channels.cr, at) - 512;
            auto byte = [](float v) { return uint8_t(std::clamp(v + .5f, 0.f, 255.f)); };
            out[0] = byte(luma + red * cr);
            out[1] = byte(luma - greenRed * cr - greenBlue * cb);
            out[2] = byte(luma + blue * cb);
            out[3] = 255;
        }
    }
}

static status_t convertYuv(GraphicBuffer& buffer, Pixels& pixels, ui::Dataspace space) {
    android_ycbcr channels{};
    auto status = buffer.lockYCbCr(GraphicBuffer::USAGE_SW_READ_OFTEN, &channels);
    if (status != OK) return status;
    using D = ui::Dataspace;
    bool hd = space == D::BT709 || (space & D::STANDARD_MASK) == int(D::STANDARD_BT709);
    bool full = space == D::JFIF || (space & D::RANGE_MASK) == int(D::RANGE_FULL);
    const int standard = space & D::STANDARD_MASK;
    const bool wide = standard == int(D::STANDARD_BT2020) ||
            standard == int(D::STANDARD_BT2020_CONSTANT_LUMINANCE);
    if (buffer.getPixelFormat() == HAL_PIXEL_FORMAT_YCBCR_P010) {
        convertP010(channels, pixels, wide || !standard, full);
        return buffer.unlock();
    }
    // Swapping both chroma inputs and matrix columns gives RGBA byte order.
    const auto& matrix = wide ? (full ? libyuv::kYvuV2020Constants : libyuv::kYvu2020Constants) : hd ? (full ? libyuv::kYvuF709Constants : libyuv::kYvuH709Constants)
                            : (full ? libyuv::kYvuJPEGConstants : libyuv::kYvuI601Constants);
    auto [w, h] = pixels.size;
    int error = libyuv::Android420ToARGBMatrix(
            static_cast<const uint8_t*>(channels.y), channels.ystride,
            static_cast<const uint8_t*>(channels.cr), channels.cstride,
            static_cast<const uint8_t*>(channels.cb), channels.cstride, channels.chroma_step,
            pixels.bytes.data(), w * 4, &matrix, w, h);
    status = buffer.unlock();
    return error ? BAD_VALUE : status;
}

status_t readPixels(const sp<GraphicBuffer>& buffer, std::shared_ptr<Pixels>& destination,
                    ui::Dataspace dataspace, float maxNits) {
    const auto conversion = conversionFor(dataspace, maxNits);
    auto pixels = std::make_shared<Pixels>();
    int w = buffer->getWidth(), h = buffer->getHeight();
    pixels->size = {w, h};
    pixels->bytes.resize(w * h * 4);
    const int format = buffer->getPixelFormat();
    if (readableYuv(*buffer)) {
        auto status = convertYuv(*buffer, *pixels, dataspace);
        if (status == OK && conversion) convertPixels(pixels->bytes, *conversion);
        if (status == OK) destination = std::move(pixels);
        return status;
    }
    if (!(buffer->getUsage() & GRALLOC_USAGE_SW_READ_MASK) ||
        (format != PIXEL_FORMAT_RGBA_8888 && format != PIXEL_FORMAT_RGBX_8888)) {
        if (!readTexture(*buffer, *pixels, dataspace, maxNits)) return INVALID_OPERATION;
        destination = std::move(pixels);
        return OK;
    }
    void* src = nullptr;
    auto status = buffer->lock(GraphicBuffer::USAGE_SW_READ_OFTEN, &src);
    if (status != OK) return status;
    for (int y = 0; y < h; ++y)
        memcpy(pixels->bytes.data() + y * w * 4,
               static_cast<uint8_t*>(src) + size_t(y) * buffer->getStride() * 4, w * 4);
    status = buffer->unlock();
    // The unused byte in CPU-written RGBX has no defined value.
    if (buffer->getPixelFormat() == PIXEL_FORMAT_RGBX_8888)
        for (size_t i = 3; i < pixels->bytes.size(); i += 4) pixels->bytes[i] = 255;
    if (status == OK && conversion) convertPixels(pixels->bytes, *conversion);
    if (status == OK) destination = std::move(pixels);
    return status;
}

struct Snapshot {
    image base;
    std::shared_ptr<Pixels> pixels;
};

image* snapshot(const std::shared_ptr<Pixels>& pixels) {
    auto size = pixels->size;
    auto snap =
            new Snapshot{{size, pixels->bytes.data(), size_t(size.width) * 4, pixels->bytes.size(),
                          1, [](image* im) { delete reinterpret_cast<Snapshot*>(im); }},
                         pixels};
    return &snap->base;
}
