#include "capture.h"
#include "compose.h"
#include "layers.h"
#include "sampling.h"
#include <binder/Binder.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>

namespace {

void check(bool ok, const char* message) {
    if (ok) return;
    fprintf(stderr, "cards: %s\n", message);
    exit(1);
}

Node& addLayer(Nodes& nodes, uint64_t id, uint64_t parent, int z = 0) {
    auto& node = nodes.emplace_back();
    node.state.id = id;
    node.state.parent = parent;
    node.state.z = z;
    return node;
}

void compareGles(DirectWindow window, const uint32_t* expected) {
    using namespace android;
    for (auto& plane : window.planes) {
        if (!plane.pixels) continue;
        auto [w, h] = plane.pixels->size;
        plane.attachment = std::make_shared<Attachment>();
        auto& buffer = plane.attachment->buffer;
        buffer = sp<GraphicBuffer>::make(w, h, PIXEL_FORMAT_RGBA_8888, 1,
                GraphicBuffer::USAGE_HW_TEXTURE | GraphicBuffer::USAGE_SW_WRITE_OFTEN, "sf-test");
        void* data;
        check(buffer->initCheck() == OK &&
              buffer->lock(GraphicBuffer::USAGE_SW_WRITE_OFTEN, &data) == OK, "upload");
        for (int y = 0; y < h; ++y)
            memcpy(static_cast<uint8_t*>(data) + buffer->getStride() * y * 4,
                   plane.pixels->bytes.data() + w * y * 4, w * 4);
        check(buffer->unlock() == OK, "unlock");
        plane.pixels.reset();
    }
    sp<GraphicBuffer> output;
    check(composeGles(window.planes, window.size, output, window.colorMatrix), "GLES composition");
    std::shared_ptr<Pixels> actual;
    check(readPixels(output, actual) == OK, "GLES result");
    for (size_t i = 0; i < actual->bytes.size(); ++i) {
        constexpr int shifts[] = {16, 8, 0, 24};
        int value = (expected[i / 4] >> shifts[i % 4]) & 255;
        if (std::abs(value - actual->bytes[i]) > 1) {
            fprintf(stderr, "pixel %zu channel %zu: expected %d, got %d\n",
                    i / 4, i % 4, value, actual->bytes[i]);
            check(false, "GLES disagrees with CPU composition");
        }
    }
}

void testLayers(bool gles = false) {
    using namespace android;
    Nodes nodes;
    auto& root = addLayer(nodes, 1, 0);
    root.color = 0x102030;
    auto& app = addLayer(nodes, 2, 1);
    app.pixels = std::make_shared<Pixels>(Pixels{
            {2, 3}, {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255,
                     0, 255, 255, 255, 255, 0, 255, 255}});
    app.bufferTransform = ui::Transform::ROT_90;
    app.destination = Rect(2, 1, 8, 5);
    app.input.emplace();
    app.input->token = sp<BBinder>::make();
    app.input->applicationInfo.token = sp<BBinder>::make();
    app.input->layoutParamsType = gui::WindowInfo::Type::BASE_APPLICATION;
    app.input->touchableRegion = Region(Rect(6, 4));
    auto& behind = addLayer(nodes, 3, 1, -1);
    behind.color = 0xffffff;
    auto& ime = addLayer(nodes, 4, 0, 1);
    ime.relative = 2;
    ime.transform.set(0, 4);
    ime.state.cropped = true;
    ime.state.right = 8;
    ime.state.bottom = 2;
    ime.state.transparency = 127;
    ime.color = 0;
    ime.input.emplace();
    ime.input->token = sp<BBinder>::make();
    ime.input->layoutParamsType = gui::WindowInfo::Type::INPUT_METHOD;
    ime.input->replaceTouchableRegionWithCrop = true;
    addLayer(nodes, 5, 0).color = 0x00ff00;
    addLayer(nodes, 6, 1).relative = 7;
    addLayer(nodes, 7, 1).relative = 6;
    LayerTree tree(nodes, {8, 6}, {{1, {8, 6}}, {5, {4, 4}}});
    DirectWindow window{1, {}, {8, 6}, {}, {}};
    tree.gather(window, 1);
    check(window.planes.size() == 4 && window.planes[0].id == 3 && window.planes[1].id == 1 &&
          window.planes[2].id == 2 && window.planes[3].id == 4, "card membership and relative Z");
    check(window.application == nodes[1].input->applicationInfo.token, "IME keeps the app token");
    auto windows = tree.inputWindows();
    check(windows.size() == 2 && windows[0].id == 4 && windows[1].id == 2, "input order");
    check(windows[0].touchableRegion.getBounds() == Rect(0, 4, 8, 6), "IME touch crop");
    auto point = windows[1].transform.transform(3, 2);
    check(windows[1].frame == Rect(2, 1, 8, 5) && point.x == 1 && point.y == 1, "input transform");
    uint32_t pixels[48];
    check(compose(window.planes, window.size, pixels), "composition");
    check(pixels[0] == 0xff102030 && pixels[10] == 0xff00ffff && pixels[15] == 0xffff0000 &&
          pixels[31] == 0xff00ff00 && pixels[39] == 0xff007f00, "rotation and dim");
    if (gles) compareGles(window, pixels);
    nodes[1].corners = gui::CornerRadii(1);
    nodes[1].destination = Rect(2, 0, 8, 6);
    nodes[3].state.hidden = true;
    nodes[1].bufferCrop = Rect(0, 0, 1, 3);
    DirectWindow cropped{1, {}, {8, 6}, {}, {}};
    LayerTree(nodes, {8, 6}, {{1, {8, 6}}}).gather(cropped, 1);
    check(compose(cropped.planes, cropped.size, pixels), "clip");
    check(pixels[2] == 0xff102030 && pixels[30] == 0xffff0000, "source crop and rounded corner");
    if (gles) compareGles(cropped, pixels);
    auto& clips = cropped.planes.at(2).clips;
    check(clips.size() == 1, "rounded clip");
    clips.push_back({{2, 1, 7, 5}, {}, gui::CornerRadii(2)});
    auto& invert = cropped.colorMatrix;
    invert[0][0] = invert[1][1] = invert[2][2] = -1;
    invert[3] = {1, 1, 1, 1};
    check(compose(cropped.planes, cropped.size, pixels, invert), "display inversion");
    check(pixels[0] == 0xffefdfcf && pixels[30] == 0xff00ffff, "invert after nested clipping");
    if (gles) compareGles(cropped, pixels);
    puts("layer and input checks passed");
}

void testMirrors() {
    using namespace android;
    Nodes nodes;
    addLayer(nodes, 1, 0).color = 0x112233;
    auto& app = addLayer(nodes, 2, 1);
    app.state.cropped = true;
    app.state.right = app.state.bottom = 4;
    app.transform.set(2, 2);
    app.color = 0xff0000;
    auto& ime = addLayer(nodes, 3, 0, 5);
    ime.relative = 2;
    ime.state.cropped = true;
    ime.state.right = ime.state.bottom = 2;
    ime.color = 0x00ff00;
    ime.secure = true;
    ime.skipScreenshot = false;
    // A second display mirrors the first one and draws its own bar on top.
    auto& screen = addLayer(nodes, 10, 0);
    screen.stack = 7;
    screen.mirrorStack = 0;
    auto& bar = addLayer(nodes, 11, 0, 9);
    bar.stack = 7;
    bar.state.cropped = true;
    bar.state.right = 8;
    bar.state.bottom = 1;
    bar.color = 0x0000ff;
    // Mirror of one window, shifted, that itself mirrors its own parent.
    auto& pane = addLayer(nodes, 20, 0);
    pane.stack = 8;
    pane.mirror = 2;
    pane.transform.set(1, 0);
    auto& loop = addLayer(nodes, 21, 2);
    loop.mirror = 2;
    constexpr extent size{8, 8};
    auto draw = [&](uint32_t stack, bool secure) {
        DirectWindow window{0, {}, size, {}, {}};
        LayerTree(nodes, size, {{1, size}}, stack).gather(window, stack ? 0 : 1);
        redact(window, nodes, secure);
        std::vector<uint32_t> pixels(64);
        check(compose(window.planes, size, pixels.data()), "mirror composition");
        for (auto& p : pixels) p &= 0xffffff;
        return pixels;
    };
    auto main = draw(0, true), copy = draw(7, true), hidden = draw(7, false), window = draw(8, true);
    check(main[2 * 8 + 5] == 0xff0000 && main[0] == 0x00ff00 && main[7] == 0x112233, "primary display");
    check(copy[0] == 0x0000ff && copy[8] == 0x00ff00 && copy[2 * 8 + 5] == 0xff0000 &&
          copy[7 * 8 + 7] == 0x112233, "display mirror");
    check(hidden[8] == 0 && hidden[2 * 8 + 5] == 0xff0000, "mirrors redact secure layers");
    check(window[0] == 0 && window[1] == 0xff0000 && window[3 * 8 + 4] == 0xff0000 &&
          window[4 * 8 + 1] == 0, "window mirror keeps the mirror's place");
    // Under the keyboard, only the app and the background count.
    auto luma = [&](Rect area, uint64_t stop) { return sampleLuma(nodes, area, stop).value_or(-1); };
    check(std::abs(luma({4, 2, 6, 6}, 3) - .2126f) < .01f, "sampled app");
    check(std::abs(luma({0, 0, 2, 2}, 0) - .7152f) < .01f, "sampled keyboard");
    check(luma({0, 0, 2, 2}, 3) < .2f, "sampling stops at a layer");
    nodes[3].mirrorStop = 2;
    auto stopped = draw(7, true);
    check(stopped[2 * 8 + 5] == 0x112233 && stopped[8] == 0x112233, "stop layer");
    puts("mirror checks passed");
}

int wake;
bool dirty = true;
std::map<uint64_t, extent> areas{{1, {300, 240}}, {2, {300, 240}}};

int collect(std::vector<DirectWindow>& scenes) {
    if (!dirty) return -EAGAIN;
    dirty = false;
    Nodes nodes;
    for (const auto& [id, size] : areas) {
        addLayer(nodes, id, 0).color = id == 1 ? 0x993311 : 0x115599;
        auto& overlay = addLayer(nodes, 10 + id, id);
        overlay.state.cropped = true;
        overlay.state.right = size.width / 2;
        overlay.state.bottom = size.height / 2;
        overlay.state.transparency = 127;
        overlay.color = 0;
    }
    LayerTree tree(nodes, {640, 480}, areas);
    for (const auto& [id, size] : areas) {
        auto& window = scenes.emplace_back(DirectWindow{
                int32_t(id), id == 1 ? "test.left" : "test.right", size, {}, {}});
        tree.gather(window, id);
    }
    return 0;
}

void event(int32_t id, CardEvent code, extent size, bool) {
    printf("card=%d event=%d size=%dx%d\n", id, int(code), size.width, size.height);
    if (code == CardEvent::Resize) areas[id] = size;
    else if (code == CardEvent::Close) areas.erase(id);
    else return;
    dirty = true;
    eventfd_write(wake, 1);
}

}  // namespace

int testCapture() {
    using namespace android;
    using Mode = gui::SecureLayerMode;
    Nodes nodes;
    auto root = sp<BBinder>::make(), parent = sp<BBinder>::make(), child = sp<BBinder>::make();
    auto& background = addLayer(nodes, 1, 0);
    background.handle = root;
    background.uid = 42;
    background.color = 0x00ff00;
    auto& container = addLayer(nodes, 2, 1);
    container.handle = parent;
    container.secure = true;
    container.state.cropped = true;
    container.state.right = container.state.bottom = 16;
    auto& secret = addLayer(nodes, 3, 2);
    secret.handle = child;
    secret.uid = 43;
    secret.pixels = std::make_shared<Pixels>(Pixels{{1, 1}, {255, 0, 0, 255}});
    secret.destination = Rect(16, 16);

    gui::CaptureArgs args;
    auto grab = [&](const sp<IBinder>& target, Mode mode, bool childrenOnly = false) {
        args.secureLayerMode = mode;
        return captureSnapshot(nodes, {32, 16}, {}, target, childrenOnly, args, {});
    };
    auto pixel = [](const gui::ScreenCaptureResults& result, int x = 0) {
        std::shared_ptr<Pixels> image;
        check(result.fenceResult.ok() && result.buffer && readPixels(result.buffer, image) == OK,
              "snapshot readback");
        check(x < image->size.width, "snapshot extent");
        const auto* p = &image->bytes[x * 4];
        return p[0] << 16 | p[1] << 8 | p[2];
    };
    auto denied = grab(root, Mode::Error);
    check(fenceStatus(denied.fenceResult) == PERMISSION_DENIED && !denied.buffer,
          "secure capture must fail closed");
    auto safe = grab(root, Mode::Redact);
    check(!safe.capturedSecureLayers && pixel(safe) == 0 && pixel(safe, 16) == 0x00ff00,
          "redact only secure content");
    auto allowed = grab(root, Mode::Capture);
    check(allowed.capturedSecureLayers && pixel(allowed) == 0xff0000, "secure capture flag");
    auto scaled = captureSnapshot(nodes, {32, 16}, {}, root, false, args, {1280, 720});
    std::shared_ptr<Pixels> actual;
    check(scaled.buffer && readPixels(scaled.buffer, actual) == OK, "scaled capture");
    for (int i = 0; i < 1280 * 720; i++) {
        const auto* p = &actual->bytes[i * 4];
        bool red = i % 1280 < 640;
        if (p[0] != (red ? 255 : 0) || p[1] != (red ? 0 : 255) || p[2] || p[3] != 255) {
            fprintf(stderr, "capture pixel %d returned %d %d %d %d\n", i, p[0], p[1], p[2], p[3]);
            check(false, "scaled capture layout");
        }
    }
    check(pixel(grab(child, Mode::Redact)) == 0, "inherit secure from outside subtree");
    check(pixel(grab(child, Mode::Error, true)) == 0, "children only");
    args.uid = 42;
    check(pixel(grab(root, Mode::Error)) == 0x00ff00, "capture UID filter");
    args.uid = gui::CaptureArgs::UNSET_UID;
    args.excludeHandles = {parent};
    check(pixel(grab(root, Mode::Error)) == 0x00ff00, "exclude descendants");
    args.excludeHandles.clear();
    args.sourceCrop.left = 16;
    args.sourceCrop.right = 32;
    args.sourceCrop.bottom = 16;
    args.frameScaleX = args.frameScaleY = .5;
    auto cropped = grab(root, Mode::Error);
    check(pixel(cropped, 7) == 0x00ff00 && cropped.buffer->getWidth() == 8,
          "ignore secure layers outside capture crop");
    args = {};
    nodes[1].skipScreenshot = true;
    check(pixel(grab(child, Mode::Capture)) == 0, "inherit screenshot exclusion");
    puts("capture policy checks passed");
    return 0;
}

static void testVideoBuffer() {
    using namespace android;
    constexpr int width = 64, height = 32;
    auto buffer = sp<GraphicBuffer>::make(width, height, HAL_PIXEL_FORMAT_YCbCr_420_888, 1,
            GraphicBuffer::USAGE_HW_TEXTURE | GraphicBuffer::USAGE_SW_WRITE_OFTEN |
                    GraphicBuffer::USAGE_SW_READ_OFTEN, "sf-video");
    if (buffer->initCheck() != OK) {
        puts("Skipping YUV test, no writable 4:2:0 buffer");
        return;
    }
    android_ycbcr channels{};
    check(buffer->lockYCbCr(GraphicBuffer::USAGE_SW_WRITE_OFTEN, &channels) == OK, "lock YUV");
    for (int y = 0; y < height; ++y) {
        auto row = static_cast<uint8_t*>(channels.y) + channels.ystride * y;
        memset(row, y < height / 2 ? 235 : 16, width / 2);
        memset(row + width / 2, 81, width / 2);
    }
    for (int y = 0; y < height / 2; ++y)
        for (int x = 0; x < width / 2; ++x) {
            size_t index = channels.cstride * y + x * channels.chroma_step;
            static_cast<uint8_t*>(channels.cb)[index] = x < width / 4 ? 128 : 90;
            static_cast<uint8_t*>(channels.cr)[index] = x < width / 4 ? 128 : 240;
        }
    check(buffer->unlock() == OK, "unlock YUV");
    Plane video{1, std::make_shared<Attachment>(), {}, {0, 0, width, height}, {}, {}, 1, 0, true};
    video.attachment->buffer = buffer;
    sp<GraphicBuffer> output;
    auto verify = [&](ui::Dataspace space, int red, int green, int blue, bool full) {
        video.dataspace = space;
        check(composeGles({video}, {width, height}, output), "YUV composition");
        for (const auto& source : {buffer, output}) {
            std::shared_ptr<Pixels> actual;
            check(readPixels(source, actual, space) == OK, "YUV readback");
            for (int i = 0; i < width * height; ++i) {
                const auto* p = &actual->bytes[i * 4];
                int luma = i < width * height / 2 ? (full ? 235 : 255) : (full ? 16 : 0);
                bool color = i % width >= width / 2;
                if (std::abs(p[0] - (color ? red : luma)) > 2 ||
                    std::abs(p[1] - (color ? green : luma)) > 2 ||
                    std::abs(p[2] - (color ? blue : luma)) > 2 || p[3] != 255) {
                    fprintf(stderr, "%s pixel %d returned %d %d %d %d\n",
                            source == output ? "GLES" : "readback", i, p[0], p[1], p[2], p[3]);
                    check(false, "YUV conversion");
                }
            }
        }
    };
    verify(ui::Dataspace::BT601_625, 254, 0, 0, false);
    verify(ui::Dataspace::BT709, 255, 24, 0, false);
    verify(ui::Dataspace::V0_BT709, 255, 24, 0, false);
    verify(ui::Dataspace::JFIF, 238, 14, 14, true);
    verify(ui::Dataspace::V0_JFIF, 238, 14, 14, true);
    puts("YUV rendering and readback passed");
}

static std::shared_ptr<Attachment> filled(int format, int width, int height, const void* pixel,
                                          size_t size) {
    using namespace android;
    auto attachment = std::make_shared<Attachment>();
    auto& buffer = attachment->buffer;
    buffer = sp<GraphicBuffer>::make(width, height, format, 1,
            GraphicBuffer::USAGE_HW_TEXTURE | GraphicBuffer::USAGE_SW_WRITE_OFTEN, "sf-color");
    void* data = nullptr;
    if (buffer->initCheck() != OK || buffer->lock(GraphicBuffer::USAGE_SW_WRITE_OFTEN, &data) != OK)
        return nullptr;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            memcpy(static_cast<uint8_t*>(data) + (y * buffer->getStride() + x) * size, pixel, size);
    check(buffer->unlock() == OK, "unlock");
    return attachment;
}

static void testColors(bool gles) {
    using namespace android;
    using D = ui::Dataspace;
    auto near = [](const uint8_t* p, int r, int g, int b, int slack = 2) {
        return std::abs(p[0] - r) <= slack && std::abs(p[1] - g) <= slack && std::abs(p[2] - b) <= slack;
    };
    check(!conversionFor(D::V0_SRGB, 0) && !conversionFor(D::UNKNOWN, 0) &&
          !conversionFor(D::V0_BT709, 0) && !conversionFor(D::V0_BT601_625, 0) &&
          !conversionFor(D::V0_JFIF, 0) && !conversionFor(D::BT709, 0), "SDR stays direct");
    check(toneMap(1000, 1000) == 203 && toneMap(5, 1000) == 5 && toneMap(180, 200) == 180,
          "tone curve ends");
    for (float peak : {600.f, 1000.f, 4000.f, 10000.f})
        for (float nits = 1, last = 0; nits <= peak; nits += 1) {
            float now = toneMap(nits, peak);
            check(now >= last && now <= 203.01f, "tone curve is monotonic");
            last = now;
        }
    struct Case { D space; float peak; int in[3]; int out[3]; };
    // Reference values from the published transfer functions and primaries.
    const Case cases[] = {
        {D::DISPLAY_P3, 0, {255, 255, 255}, {255, 255, 255}},
        {D::DISPLAY_P3, 0, {128, 128, 128}, {128, 128, 128}},
        {D::DISPLAY_P3, 0, {255, 0, 0}, {255, 0, 0}},
        {D::DISPLAY_P3, 0, {100, 150, 100}, {83, 151, 96}},
        {D::BT2020_PQ, 1000, {0, 0, 0}, {0, 0, 0}},
        {D::BT2020_PQ, 1000, {192, 192, 192}, {255, 255, 255}},
        {D::BT2020_HLG, 0, {255, 255, 255}, {255, 255, 255}},
        {D::V0_SRGB_LINEAR, 0, {55, 55, 55}, {128, 128, 128}},
    };
    for (const auto& c : cases) {
        std::vector<uint8_t> pixel{uint8_t(c.in[0]), uint8_t(c.in[1]), uint8_t(c.in[2]), 255};
        const auto source = pixel;
        convertPixels(pixel, *conversionFor(c.space, c.peak));
        if (!near(pixel.data(), c.out[0], c.out[1], c.out[2]))
            fprintf(stderr, "dataspace %x returned %d %d %d\n", unsigned(c.space), pixel[0], pixel[1],
                    pixel[2]);
        check(near(pixel.data(), c.out[0], c.out[1], c.out[2]), "colour conversion");
        if (!gles) continue;
        // The shader and the table must agree over the whole ramp.
        for (int v = 0; v < 256; v += 15) {
            const uint8_t in[4] = {uint8_t(v), uint8_t(255 - v), uint8_t(source[2]), 255};
            std::vector<uint8_t> expected(in, in + 4);
            convertPixels(expected, *conversionFor(c.space, c.peak));
            Plane plane{1, filled(PIXEL_FORMAT_RGBA_8888, 4, 4, in, 4), {}, {0, 0, 4, 4}, {}, {}, 1, 0,
                        true, c.space, c.peak};
            sp<GraphicBuffer> output;
            std::shared_ptr<Pixels> actual;
            check(composeGles({plane}, {4, 4}, output) && readPixels(output, actual) == OK, "HDR draw");
            const auto* p = actual->bytes.data();
            if (!near(p, expected[0], expected[1], expected[2], 3))
                fprintf(stderr, "dataspace %x input %d: shader %d %d %d, table %d %d %d\n",
                        unsigned(c.space), v, p[0], p[1], p[2], expected[0], expected[1], expected[2]);
            check(near(p, expected[0], expected[1], expected[2], 3), "shader colour conversion");
        }
    }
    if (!gles) return;
    // Half floats at 2.0 are brighter than SDR white and must clamp.
    const uint16_t bright[4] = {0x4000, 0x3800, 0, 0x3c00};
    if (auto source = filled(PIXEL_FORMAT_RGBA_FP16, 4, 4, bright, 8)) {
        std::shared_ptr<Pixels> actual;
        if (readPixels(source->buffer, actual, D::V0_SCRGB_LINEAR) == OK)
            check(near(actual->bytes.data(), 255, 188, 0), "scRGB clamp");
        else puts("Skipping half float test, GLES cannot sample it");
    } else puts("Skipping half float test, no such buffer");
    const uint32_t deep = 3u << 30 | 767u << 20 | 767u << 10 | 767u;
    if (auto source = filled(PIXEL_FORMAT_RGBA_1010102, 4, 4, &deep, 4)) {
        std::shared_ptr<Pixels> actual;
        if (readPixels(source->buffer, actual, D::BT2020_PQ, 1000) == OK)
            check(near(actual->bytes.data(), 254, 254, 254, 3), "10-bit PQ");
        else puts("Skipping 10-bit test, GLES cannot sample it");
    } else puts("Skipping 10-bit test, no such buffer");
    puts("colour conversion passed");
}

static void testEffects() {
    using namespace android;
    constexpr extent size{64, 64};
    auto draw = [&](Nodes& nodes, std::vector<uint32_t>& out) {
        DirectWindow window{0, {}, size, {}, {}};
        LayerTree(nodes, size, {}).gather(window);
        out.assign(size.width * size.height, 0);
        check(composeOnGpu(window.planes, size, out.data()), "effects");
    };
    auto at = [&](const std::vector<uint32_t>& p, int x, int y) { return p[y * size.width + x] & 0xffffff; };
    auto grey = [&](const std::vector<uint32_t>& p, int x, int y) { return int(at(p, x, y) & 255); };
    auto crop = [](Node& node, int l, int t, int r, int b) {
        node.state.cropped = true;
        node.state.left = l;
        node.state.top = t;
        node.state.right = r;
        node.state.bottom = b;
    };
    globalShadow().ambientColor = {0, 0, 0, .3f};
    globalShadow().spotColor = {0, 0, 0, .5f};
    globalShadow().lightPos = {0, -100, 600};
    globalShadow().lightRadius = 400;
    std::vector<uint32_t> p;
    Nodes nodes;
    addLayer(nodes, 1, 0).color = 0xffffff;
    auto& window = addLayer(nodes, 2, 0, 1);
    crop(window, 16, 16, 48, 48);
    window.color = 0xff0000;
    window.shadowRadius = 8;
    draw(nodes, p);
    check(at(p, 32, 32) == 0xff0000 && at(p, 1, 1) > 0xf0f0f0, "shadow stays near its caster");
    check(grey(p, 32, 49) < 215 && grey(p, 32, 49) < grey(p, 32, 14), "shadow falls downwards");
    check(grey(p, 32, 49) < grey(p, 32, 52) && grey(p, 32, 52) <= grey(p, 32, 60), "shadow fades");

    nodes[1].shadowRadius = 0;
    nodes[1].border.strokeWidth = 2;
    nodes[1].border.color = 0xff00ff00;
    draw(nodes, p);
    check(at(p, 14, 32) == 0x00ff00 && at(p, 13, 32) == 0xffffff && at(p, 16, 32) == 0xff0000, "border");

    nodes[1].border = {};
    auto& cast = nodes[1].boxShadows.boxShadows.emplace_back();
    cast.color = 0xff0000ff;
    cast.offsetX = 6;
    draw(nodes, p);
    check(at(p, 52, 32) == 0x0000ff && at(p, 12, 32) == 0xffffff && at(p, 32, 32) == 0xff0000,
          "box shadow offset");

    // A hard edge behind a translucent pane.
    nodes[1].boxShadows = {};
    nodes[1].color.reset();
    nodes[1].blurRadius = 12;
    auto& half = addLayer(nodes, 3, 1);
    crop(half, 0, 0, 32, 64);
    half.color = 0;
    draw(nodes, p);
    check(at(p, 31, 4) == 0 && at(p, 33, 4) == 0xffffff, "backdrop outside the blur");
    check(grey(p, 28, 32) > 20 && grey(p, 36, 32) < 235 && grey(p, 18, 32) < grey(p, 31, 32) &&
          grey(p, 31, 32) < grey(p, 46, 32), "backdrop blur");

    // Left half red, right half blue.
    nodes.clear();
    addLayer(nodes, 1, 0).color = 0;
    auto& sheet = addLayer(nodes, 2, 1);
    sheet.attachment = std::make_shared<Attachment>();
    auto& buffer = sheet.attachment->buffer;
    buffer = sp<GraphicBuffer>::make(32, 32, PIXEL_FORMAT_RGBA_8888, 1,
            GraphicBuffer::USAGE_HW_TEXTURE | GraphicBuffer::USAGE_SW_WRITE_OFTEN, "sf-warp");
    void* data;
    check(buffer->lock(GraphicBuffer::USAGE_SW_WRITE_OFTEN, &data) == OK, "warp source");
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x)
            static_cast<uint32_t*>(data)[y * buffer->getStride() + x] = x < 16 ? 0xff0000ff : 0xffff0000;
    buffer->unlock();
    draw(nodes, p);
    check(at(p, 15, 8) == 0xff0000 && at(p, 16, 8) == 0x0000ff && at(p, 40, 8) == 0, "unwarped");
    nodes[1].extend = RIGHT;
    draw(nodes, p);
    check(at(p, 60, 8) == 0x0000ff && at(p, 60, 40) == 0, "edge extension");
    nodes[1].extend = 0;
    nodes[1].stretch = {.width = 32, .height = 32, .vectorX = .5f, .vectorY = 0, .maxAmountX = 32,
                        .maxAmountY = 32, .mappedChildBounds = {0, 0, 32, 32}};
    draw(nodes, p);
    check(at(p, 0, 8) == 0xff0000 && at(p, 17, 8) == 0xff0000 && at(p, 31, 8) == 0x0000ff, "stretch");
    nodes[1].stretch = {};
    nodes[1].tint[0][0] = 0;
    draw(nodes, p);
    check(at(p, 4, 8) == 0 && at(p, 20, 8) == 0x0000ff, "layer colour transform");
    puts("effects passed");
}

int testGles() {
    testLayers(true);
    testMirrors();
    testVideoBuffer();
    testColors(true);
    testEffects();
    puts("GLES comparison passed");
    return 0;
}

int testCards() {
    testLayers();
    wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    check(wake >= 0, "eventfd");
    auto dispatch = [] {
        eventfd_t n;
        return eventfd_read(wake, &n) == 0;
    };
    int status = presentDirect({wake, collect, dispatch, [](unsigned) { return !areas.empty(); },
                                event, false});
    close(wake);
    return status;
}
