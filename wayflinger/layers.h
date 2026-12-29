#pragma once
#include "direct.h"
#include <gui/WindowInfo.h>
#include <gui/LayerState.h>
#include <string>
#include <ui/BlurRegion.h>
#include <ui/EdgeExtensionEffect.h>
#include <ui/ShadowSettings.h>
#include <map>
#include <optional>
#include <set>

struct Node {
    android::wp<android::IBinder> handle;
    layer state{};
    std::shared_ptr<Pixels> pixels;
    std::optional<android::gui::WindowInfo> input;
    android::gui::TrustedOverlay trust = android::gui::TrustedOverlay::UNSET;
    uid_t uid;
    bool detached = false;
    bool container;
    uint32_t producer = 0;
    uint64_t frame = 0;
    std::shared_ptr<android::gui::BufferReleaseChannel::ProducerEndpoint> releases;
    std::shared_ptr<Attachment> attachment;
    std::vector<std::weak_ptr<const uint64_t>> inUse; // latched here and not yet returned
    android::ui::Transform transform;
    android::Rect destination = android::Rect::INVALID_RECT;
    android::Rect bufferCrop = android::Rect::INVALID_RECT;
    extent cardBounds{};
    uint32_t bufferTransform = 0;
    // The camera marks its buffers to stay fixed to the panel however the screen is turned.
    bool fixedToPanel = false;
    // How WM says that a card is turned. No layer above it: not turned.
    std::optional<uint32_t> turn;
    uint32_t panelTurn = 0; // from the card, for buffers fixed to the panel
    android::ui::Dataspace dataspace = android::ui::Dataspace::UNKNOWN;
    bool ignoreDestination = false, opaque = false;
    bool secure = false, skipScreenshot = false;
    uint64_t relative = 0;
    std::optional<uint32_t> color;
    android::gui::CornerRadii corners;
    float maxNits = 0;
    android::mat4 tint{};
    std::optional<android::vec4> background; // behind the buffer
    bool dropInput = false;
    android::StretchEffect stretch;
    int extend = 0; // CanonicalDirections
    float shadowRadius = 0;
    android::gui::BoxShadowSettings boxShadows;
    android::gui::BorderSettings border;
    int blurRadius = 0;
    float blurScale = 1;
    std::vector<android::BlurRegion> blurRegions;
    // Of a root layer. Its descendants are on the same display.
    uint32_t stack = android::ui::DEFAULT_LAYER_STACK.id;
    // A mirror repeats another subtree, or everything on a layer stack.
    uint64_t mirror = 0, mirrorStop = 0;
    std::optional<uint32_t> mirrorStack;
    // Android's mouse cursor. The host already draws one over its own windows.
    bool cursor = false;
};

using Nodes = std::vector<Node>;
// Layer ids are 31 bits, so the background behind a buffer can share its layer's.
constexpr uint64_t backgroundPlane = 1ull << 62;
constexpr uint64_t layerOf(uint64_t plane) { return plane & 0x7fffffff; }
// Layers with a flag that covers their descendants.
std::set<uint64_t> covered(const Nodes& nodes, bool Node::*flag);
// Black out secure layers and drop the ones that hide from screenshots.
void redact(DirectWindow& window, const Nodes& nodes, bool showSecure);
Node* findNode(Nodes& nodes, const android::sp<android::IBinder>& handle);
std::optional<android::ui::Size> contentSize(const Node& node);
void updatePanelTurns(Nodes& nodes);

// Set by system_server for every elevated layer.
android::ShadowSettings& globalShadow();

// Geometry follows real parents. Drawing and hit testing follow relative Z.
class LayerTree {
  public:
    LayerTree(const Nodes& nodes, extent display, const std::map<uint64_t, extent>& areas,
              uint32_t stack = android::ui::DEFAULT_LAYER_STACK.id);
    void gather(DirectWindow& window, uint64_t root = 0) const;
    std::vector<android::gui::WindowInfo> inputWindows() const;

  private:
    struct Entry {
        const Node* node = nullptr;
        android::ui::Transform transform;
        android::FloatRect bounds{};
        android::FloatRect outer{}; // the parent's bounds, which also clip effects
        size_t outerClips = 0;
        android::StretchEffect stretch;
        int extend = 0;
        android::mat4 tint{};
        bool dropInput = false;
        std::vector<Clip> clips;
        float opacity = 1;
        bool trusted = false;
        uint64_t root = 0;
        uint64_t key = 0; // layer id, plus the instance of a mirrored copy
    };
    void addEffects(DirectWindow& window, const Entry& entry) const;
    android::ui::LogicalDisplayId displayId;
    std::map<uint64_t, Entry> entries;
    std::vector<const Entry*> ordered;
};
