#pragma once
#include "color.h"
#include "pixels.h"
#include <gui/BufferReleaseChannel.h>
#include <gui/CornerRadii.h>
#include <gui/ITransactionCompletedListener.h>
#include <math/mat4.h>
#include <ui/GraphicBuffer.h>
#include <ui/StretchEffect.h>
#include <atomic>
#include <memory>
#include <string>
#include <vector>
extern "C" {
#include "scene.h"
}

// One Android buffer as latched on a layer. The destructor returns it to its
// producer, so the last holder decides when: the layer while the host has not
// seen it, otherwise the host's wl_buffer.release.
struct Attachment {
    android::sp<android::GraphicBuffer> buffer;
    android::ReleaseCallbackId id;
    android::sp<android::ITransactionCompletedListener> listener;
    std::shared_ptr<android::gui::BufferReleaseChannel::ProducerEndpoint> channel;
    // Its frame number. Expires only after the destructor has told the client.
    std::shared_ptr<const uint64_t> frame;
    std::atomic_bool superseded = false; // a completion waits for the release
    ~Attachment();
};

struct Clip {
    android::FloatRect bounds;
    android::ui::Transform inverse;
    android::gui::CornerRadii corners;
    bool operator==(const Clip&) const = default;
};

// Something drawn from a layer's outline rather than its content.
struct Effect {
    enum Kind { Shadow, Blur, Border } kind;
    android::FloatRect shape;      // layer space
    android::ui::Transform inverse; // display to layer space
    android::gui::CornerRadii corners;
    float sigma = 0;               // softness of a shadow or blur
    float stroke = 0;
    float zoom = 1;                // of the blurred backdrop
    bool hollow = false;           // keep a shadow out of the shape it surrounds
    android::FloatRect hole{};
    android::vec4 color{};         // straight alpha
    bool operator==(const Effect&) const = default;
};

// Bounds in display pixels, with an inverse map to the original buffer.
struct Plane {
    uint64_t id;
    std::shared_ptr<Attachment> attachment;
    std::shared_ptr<Pixels> pixels;
    android::FloatRect bounds;
    android::ui::Transform sample;
    std::vector<Clip> clips;
    float opacity;
    uint32_t color;
    bool opaque;
    android::ui::Dataspace dataspace = android::ui::Dataspace::UNKNOWN;
    float maxNits = 0;
    std::optional<Effect> effect; // replaces the content
    // Content warps, applied in layer space.
    android::ui::Transform local;
    android::StretchEffect stretch;
    std::optional<android::FloatRect> edge; // repeat the edge pixels beyond this
    android::mat4 tint{};
    bool operator==(const Plane&) const = default;

    std::optional<Conversion> conversion() const {
        return attachment || pixels ? conversionFor(dataspace, maxNits) : std::nullopt;
    }
    bool warped() const { return edge || stretch.hasEffect(); }
    bool tinted() const { return tint != android::mat4{}; }
};

struct DirectWindow {
    int32_t card;
    std::string package;
    extent size;
    std::vector<Plane> planes;
    android::sp<android::IBinder> application;
    bool raise = false;
    android::mat4 colorMatrix{};
    uint32_t orientations = 0; // mir_shell mask, 0 for any
};

enum class CardEvent { Resize = 1, Close, Activate, Hide, Show };

struct CardStatus {
    extent logical{};
    bool mapped = false, active = false, suspended = false;
    uint64_t frames = 0, gles = 0, shm = 0, losses = 0;
};

// All calls run on the presentation thread. collect returns -EAGAIN when
// nothing changed. Returning false from dispatch or submitted closes the window.
struct DirectSource {
    int fd;
    int (*collect)(std::vector<DirectWindow>& windows);
    bool (*dispatch)();
    bool (*submitted)(unsigned frame);
    // turned: the window is upright on a wide panel, or the other way round.
    void (*cardEvent)(int32_t card, CardEvent event, extent size, bool turned);
    bool publish = true;
    void (*fit)(extent size, bool exact) = nullptr;
    void (*report)(int32_t card, const CardStatus&) = nullptr;
    // The host's refresh period and the time of one refresh. Either can be 0.
    void (*refresh)(int64_t period, int64_t seen) = nullptr;
};

enum class Presentation { Copy, Shm, Direct };
struct HostOutput {
    int64_t period = 0;
    extent size{};
    int scale = 1;
};
Presentation choosePresentation(bool lomiri, HostOutput* output = nullptr);
// Test hooks targeting one card (0 = full UI).
void dropConnection(int32_t card);
void stallCard(int32_t card);
int presentDirect(const DirectSource& source);
