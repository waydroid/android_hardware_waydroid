#include "platform.h"
#include "clipboard.h"
#include <android/log.h>
#include <android/os/IInputFlinger.h>
#include <binder/IPCThreadState.h>
#include <binder/IServiceManager.h>
#include <binder/PermissionCache.h>
#include <binder/ProcessState.h>
#include <gui/ISurfaceComposer.h>
#include <gui/SchedulingPolicy.h>
#include <gui/SurfaceComposerClient.h>
#include <gui/SurfaceControl.h>
#include <gui/TransactionState.h>
#include <private/android_filesystem_config.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>
#include "layers.h"
#include "output.h"
#include "sampling.h"
#include "display.h"
#include "pixels.h"
#include "capture.h"
#include "compose.h"
#include <future>
#include <android/gui/LayerCaptureArgs.h>
#include <android/gui/DisplayCaptureArgs.h>

extern "C" {
#include "source.h"
}

using namespace android;
using binder::Status;

namespace {

void diagnostic(const char* format, ...) {
    va_list args;
    va_start(args, format);
    __android_log_vprint(ANDROID_LOG_ERROR, "Wayflinger", format, args);
    va_end(args);
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
}

void unsupported(unsigned code) {
    auto ipc = IPCThreadState::self();
    diagnostic("unsupported code=%u uid=%u pid=%d\n", code, ipc->getCallingUid(),
               ipc->getCallingPid());
}

class Client final : public gui::ISurfaceComposerClientDelegator {
  public:
    ~Client() override;
    Client() : ISurfaceComposerClientDelegator(sp<gui::ISurfaceComposerClientDefault>::make()) {}
    Status getSchedulingPolicy(gui::SchedulingPolicy* out) override {
        return gui::getSchedulingPolicy(out);
    }
    Status createSurface(const std::string&, int32_t, const sp<IBinder>&, const gui::LayerMetadata&,
                         gui::CreateSurfaceResult*) override;
    Status mirrorSurface(const sp<IBinder>& source, const sp<IBinder>& stopAt,
                         gui::CreateSurfaceResult*) override;
    Status mirrorDisplay(int64_t display, gui::CreateSurfaceResult*) override;
    // No frame statistics are kept.
    Status clearLayerFrameStats(const sp<IBinder>&) override { return Status::ok(); }
    Status getLayerFrameStats(const sp<IBinder>&, gui::FrameStats* out) override {
        *out = {};
        return Status::ok();
    }
    // setup runs before the layer is visible to other threads.
    Status create(const std::string& name, int32_t flags, const sp<IBinder>& parent,
                  const gui::LayerMetadata& metadata, gui::CreateSurfaceResult* out,
                  const std::function<void(Node&)>& setup = {});
    status_t onTransact(uint32_t code, const Parcel& data, Parcel* reply, uint32_t flags) override {
        if (code != TRANSACTION_createSurface && code != TRANSACTION_getSchedulingPolicy &&
            code != TRANSACTION_mirrorSurface && code != TRANSACTION_mirrorDisplay &&
            code != TRANSACTION_clearLayerFrameStats && code != TRANSACTION_getLayerFrameStats)
            unsupported(code);
        return BnSurfaceComposerClient::onTransact(code, data, reply, flags);
    }
};

bool initService = false;

bool privilegedClient() {
    auto ipc = IPCThreadState::self();
    return ipc->getCallingUid() == getuid() ||
           (initService &&
            PermissionCache::checkPermission(String16("android.permission.ACCESS_SURFACE_FLINGER"),
                                             ipc->getCallingPid(), ipc->getCallingUid()));
}
bool readsScreen() {
    auto ipc = IPCThreadState::self();
    return ipc->getCallingUid() == getuid() ||
            PermissionCache::checkPermission(String16("android.permission.READ_FRAME_BUFFER"),
                                             ipc->getCallingPid(), ipc->getCallingUid());
}
class Composer final : public waydroid::DisplayComposer {
  public:
    // Software composition has no tunneled video or hardware overlay planes.
    Status addTunnelModeEnabledListener(
            const sp<gui::ITunnelModeEnabledListener>& listener) override {
        return listener->onTunnelModeEnabledChanged(false);
    }
    Status removeTunnelModeEnabledListener(const sp<gui::ITunnelModeEnabledListener>&) override {
        return Status::ok();
    }
    Status bootFinished() override {
        if (!initService || IPCThreadState::self()->getCallingUid() != getuid())
            return Status::fromExceptionCode(Status::EX_SECURITY);
        if (__system_property_set("service.bootanim.exit", "1"))
            return Status::fromExceptionCode(Status::EX_ILLEGAL_STATE);
        return Status::ok();
    }
    Status getHdrOutputConversionSupport(bool* out) override {
        *out = false;
        return Status::ok();
    }
    // No frame-event history is kept, so clients see no supported timestamps.
    Status getSupportedFrameTimestamps(std::vector<gui::FrameEvent>* out) override {
        out->clear();
        return Status::ok();
    }
    Status onPullAtom(int32_t, gui::PullAtomData* out) override {
        *out = {};
        return Status::ok();
    }
    Status getDisplayDecorationSupport(
            const sp<IBinder>&, std::optional<gui::DisplayDecorationSupport>* out) override {
        out->reset();
        return Status::ok();
    }
    Status setGlobalShadowSettings(const gui::Color& ambient, const gui::Color& spot, float lightY,
                                   float lightZ, float lightRadius) override;
    Status getGpuContextPriority(int32_t* out) override {
        *out = 0;
        return Status::ok();
    }
    Status getOverlaySupport(gui::OverlayProperties* out) override {
        *out = {};
        return Status::ok();
    }
    Status getSchedulingPolicy(gui::SchedulingPolicy* out) override {
        return gui::getSchedulingPolicy(out);
    }
    Status createVirtualDisplay(const std::string& name, bool secure, OptimizationPolicy,
                                const std::string& id, float rate, sp<IBinder>* out) override;
    Status destroyVirtualDisplay(const sp<IBinder>& token) override;
    Status addRegionSamplingListener(const gui::ARect& area, const sp<IBinder>& stop,
                                     const sp<gui::IRegionSamplingListener>&) override;
    Status addRegionSamplingListenerWithStopLayerId(
            const gui::ARect& area, int32_t stop,
            const sp<gui::IRegionSamplingListener>&) override;
    Status removeRegionSamplingListener(const sp<gui::IRegionSamplingListener>&) override;
    Status getRegionSamplingListeners(std::vector<gui::RegionSamplingDescriptor>* out) override;
    Status captureLayersSync(const gui::LayerCaptureArgs& args,
                             gui::ScreenCaptureResults* out) override;
    Status captureLayers(const gui::LayerCaptureArgs& args,
                         const sp<gui::IScreenCaptureListener>& listener) override;
    Status captureDisplay(const gui::DisplayCaptureArgs& args,
                          const sp<gui::IScreenCaptureListener>& listener) override;
    Status captureDisplayById(int64_t id, const gui::CaptureArgs& args,
                              const sp<gui::IScreenCaptureListener>& listener) override;
    Status createConnection(sp<gui::ISurfaceComposerClient>* out) override {
        *out = sp<Client>::make();
        return Status::ok();
    }
    status_t onTransact(uint32_t code, const Parcel& data, Parcel* reply, uint32_t flags) override {
        auto status = gui::BnSurfaceComposer::onTransact(code, data, reply, flags);
        if (status == UNKNOWN_TRANSACTION) unsupported(code);
        return status;
    }
};

const char* presentation = "copy";
bool windowMode = false;
extent displaySize{};


constexpr uint32_t RegisterCard = IBinder::FIRST_CALL_TRANSACTION + 0x5740;
constexpr uint32_t UnregisterCard = RegisterCard + 1;
constexpr uint32_t SetFullUi = RegisterCard + 2;
constexpr uint32_t kCardBounds = 0x57590005;
constexpr uint32_t RaiseCard = RegisterCard + 3;
constexpr uint32_t SetCardOrientations = RegisterCard + 4;
const String16 kCardInterface("waydroid.sf.HostCards");

struct HostCard {
    uint64_t root;
    String16 package;
    sp<IBinder> owner;
    CardStatus status{};
    bool raise = false;
    uint32_t orientations = 0;
};

struct BufferCache {
    sp<IBinder::DeathRecipient> death;
    std::map<uint64_t, sp<GraphicBuffer>> buffers;

    struct Update {
        sp<IBinder::DeathRecipient> death;
        std::set<uint64_t> removed;
        std::map<uint64_t, sp<GraphicBuffer>> added;
    };
};

using CacheUpdates = std::map<sp<IBinder>, BufferCache::Update>;

struct Completion {
    std::vector<ListenerCallbacks> callbacks;
    std::vector<SurfaceStats> surfaces;
    // Only for clients that learn about a free buffer from ON_COMPLETE.
    std::vector<std::shared_ptr<Attachment>> current;
    bool mustWait = false;
    // Per surface, the buffers in use once this one was latched. It is the last.
    std::vector<std::vector<std::weak_ptr<const uint64_t>>> inUse;
    nsecs_t latch = -1;
};

using Clock = std::chrono::steady_clock;

struct Pending {
    TransactionState state;
    sp<IBinder> token;
    Clock::time_point received = Clock::now();
};

struct Session {
    std::mutex lock;
    int wake = -1;
    pid_t owner = -1;
    bool system = false;
    Client* bootstrap = nullptr;
    std::vector<Completion> batch;
    std::list<Completion> staged;
    std::mutex callbackLock;
    std::list<Completion> completing;
    std::atomic<nsecs_t> completeBy = 0; // when to stop waiting for the host
    size_t peakWaiting = 0;
    std::chrono::steady_clock::time_point deadline;
    bool redraw = false;
    uint64_t deferred = 0, submitted = 0;
    sp<IBinder> token, root;
    sp<IBinder::DeathRecipient> death;
    std::atomic<bool> retiring = false;
    Nodes nodes;
    std::map<int32_t, HostCard> cards;
    std::map<sp<IBinder>, std::shared_ptr<Output>> outputs;
    bool fullUi = true;
    bool requested = true; // false until the host opens something after boot
    mat4 colorMatrix;
    int32_t nextLayer = 1;
    enum Phase { Idle, Preparing, Ready, Latched } phase = Idle;
    std::condition_variable changed;
    sp<Composer> compositor;
    std::map<sp<IBinder>, BufferCache> caches;
    std::list<Pending> pending;
    bool closing = false;
    bool clearRequested = false;
    std::thread worker;
} session;

// Never destroyed: its thread runs until the process ends.
RegionSampler& sampler = *new RegionSampler([] {
    std::lock_guard guard(session.lock);
    return session.nodes;
});

// A detached layer can still be reparented while a client holds its handle.
// Queued transactions also keep their target handles alive.
void collectDetached() {
    auto& nodes = session.nodes;
    std::set<uint64_t> removed;
    for (;;) {
        auto count = removed.size();
        for (auto& node : nodes) {
            if (removed.count(node.state.parent)) {
                node.detached = true;
                node.state.parent = 0;
            }
            if (node.detached && !node.handle.promote()) removed.insert(node.state.id);
        }
        if (count == removed.size()) break;
    }
    std::erase_if(nodes, [&](const Node& n) { return removed.count(n.state.id); });
    std::erase_if(session.cards, [&](const auto& entry) {
        return removed.count(entry.second.root);
    });
}

void retire() {
    session.retiring = true;
    session.changed.notify_one();
}

Client::~Client() {
    std::lock_guard guard(session.lock);
    if (session.bootstrap == this) {
        session.bootstrap = nullptr;
        if (!session.closing) retire();
    }
}

class CacheDeath final : public IBinder::DeathRecipient {
    void binderDied(const wp<IBinder>&) override {
        BufferCache retired;
        {
            std::lock_guard guard(session.lock);
            auto it = std::find_if(session.caches.begin(), session.caches.end(),
                                   [&](const auto& entry) { return entry.second.death.get() == this; });
            if (it == session.caches.end()) return;
            retired = std::move(it->second);
            session.caches.erase(it);
        }
        printf("cache owner died buffers=%zu\n", retired.buffers.size());
    }
};

// A Shell transaction can combine buffers from several clients. The token
// follows the buffer even when a different UID submits or evicts it.
status_t resolveBuffers(TransactionState& state, CacheUpdates& updates, bool& missing) {
    for (const auto& key : state.mUncacheBuffers) {
        auto owner = key.token.promote();
        if (!owner) return PERMISSION_DENIED;
        auto it = session.caches.find(owner);
        if (it != session.caches.end() && it->second.buffers.count(key.id))
            updates[owner].removed.insert(key.id);
    }
    for (auto& entry : state.mComposerStates) {
        auto& c = entry.state;
        if (!(c.what & layer_state_t::eBufferChanged) || !c.bufferData) continue;
        auto& data = *c.bufferData;
        if (!data.flags.test(BufferData::BufferDataChange::cachedBufferChanged)) continue;
        auto owner = data.cachedBuffer.token.promote();
        if (!owner || !owner->remoteBinder()) return PERMISSION_DENIED;
        const auto id = data.cachedBuffer.id;
        auto& update = updates[owner];
        auto it = session.caches.find(owner);
        const auto* cache = it == session.caches.end() ? nullptr : &it->second.buffers;
        if (data.buffer) {
            if (data.buffer->getId() != id) return BAD_VALUE;
            if (cache && cache->count(id)) update.removed.insert(id);
            update.added[id] = data.buffer;
        } else if (auto added = update.added.find(id); added != update.added.end()) {
            data.buffer = added->second;
        } else {
            if (!cache || !cache->count(id) || update.removed.count(id)) {
                diagnostic("missing cached buffer %llu\n", (unsigned long long)id);
                missing = true;
                continue;
            }
            data.buffer = cache->at(id);
            if (!initService) printf("cache hit %llu\n", (unsigned long long)id);
        }
    }
    size_t owners = session.caches.size();
    for (const auto& [owner, update] : updates) {
        auto it = session.caches.find(owner);
        if (it == session.caches.end()) ++owners;
        size_t count = it == session.caches.end() ? 0 : it->second.buffers.size();
        if (count - update.removed.size() + update.added.size() > 4096) return NO_MEMORY;
    }
    return owners <= 256 ? OK : NO_MEMORY;
}

status_t commitBuffers(CacheUpdates& updates) {
    for (auto& [owner, update] : updates) {
        if (session.caches.count(owner)) continue;
        auto death = sp<CacheDeath>::make();
        auto status = owner->linkToDeath(death);
        if (status != OK) {
            for (auto& [token, previous] : updates)
                if (previous.death) token->unlinkToDeath(previous.death);
            return status;
        }
        update.death = death;
    }
    for (auto& [owner, update] : updates) {
        auto& cache = session.caches[owner];
        if (update.death) cache.death = std::move(update.death);
        for (auto id : update.removed) {
            cache.buffers.erase(id);
            if (!initService) printf("cache removed %llu\n", (unsigned long long)id);
        }
        cache.buffers.merge(update.added);
        if (cache.buffers.empty()) {
            owner->unlinkToDeath(cache.death);
            session.caches.erase(owner);
        }
    }
    return OK;
}

class TaskDeath final : public IBinder::DeathRecipient {
    void binderDied(const wp<IBinder>& token) override {
        std::lock_guard guard(session.lock);
        if (session.death.get() != this || session.closing) return;
        printf("task died pending=%zu preparing=%d\n", session.pending.size(),
               session.phase == Session::Preparing);
        retire();
    }
};

class TaskController final : public BBinder {
    status_t onTransact(uint32_t code, const Parcel& data, Parcel* reply, uint32_t flags) override {
        if (code < OpenTask || code > CloseTask)
            return BBinder::onTransact(code, data, reply, flags);
        auto ipc = IPCThreadState::self();
        if (ipc->getCallingUid() != getuid() || ipc->getCallingPid() <= 0) return PERMISSION_DENIED;
        if (data.readInt32() != kTaskId) return BAD_VALUE;
        auto token = data.readStrongBinder();
        if (!token || !token->remoteBinder()) return BAD_VALUE;
        std::lock_guard guard(session.lock);
        if (session.closing) return DEAD_OBJECT;
        if (session.retiring) return WOULD_BLOCK;
        if (code == OpenTask) {
            if (session.token) return ALREADY_EXISTS;
            auto death = sp<TaskDeath>::make();
            auto status = token->linkToDeath(death);
            if (status != OK) return status;
            session.death = death;
            session.token = token;
            session.owner = ipc->getCallingPid();
            return OK;
        }
        if (session.token != token || session.owner != ipc->getCallingPid())
            return PERMISSION_DENIED;
        if (code == CloseTask) {
            retire();
            return OK;
        }
        auto handle = data.readStrongBinder();
        if (session.nodes.empty() || session.nodes.front().handle.promote() != handle ||
            !session.nodes.front().container)
            return BAD_VALUE;
        if (session.root) return ALREADY_EXISTS;
        session.root = handle;
        printf("bound task=%d pid=%d\n", kTaskId, session.owner);
        return OK;
    }
};

Status Client::createSurface(const std::string& name, int32_t flags, const sp<IBinder>& parent,
                             const gui::LayerMetadata& metadata, gui::CreateSurfaceResult* out) {
    return create(name, flags, parent, metadata, out);
}

Status Client::create(const std::string& name, int32_t flags, const sp<IBinder>& parent,
                      const gui::LayerMetadata& metadata, gui::CreateSurfaceResult* out,
                      const std::function<void(Node&)>& setup) {
    using C = gui::ISurfaceComposerClient;
    bool privileged = privilegedClient();
    std::lock_guard guard(session.lock);
    auto ipc = IPCThreadState::self();
    const auto uid = ipc->getCallingUid();
    if (session.retiring || !ipc->getCallingPid() ||
        (!session.system && (uid != getuid() || session.owner != ipc->getCallingPid())) ||
        (session.nodes.empty() && uid != getuid()))
        return Status::fromExceptionCode(Status::EX_SECURITY);
    if (session.phase != Session::Preparing) collectDetached();
    // Bounds the linear handle lookups. Each open app adds 10-20 layers.
    if (session.closing || session.nodes.size() >= 4096 || session.nextLayer == INT32_MAX)
        return Status::fromExceptionCode(Status::EX_ILLEGAL_STATE);
    const int type = flags & C::eFXSurfaceMask;
    if (type != C::eFXSurfaceContainer && type != C::eFXSurfaceEffect &&
        type != C::eFXSurfaceBufferState && type != C::eFXSurfaceBufferQueue) {
        unsupported(flags);
        return Status::fromExceptionCode(Status::EX_UNSUPPORTED_OPERATION);
    }
    // The rest only matters to a hardware composer or for protected memory.
    if (flags & C::eNonPremultiplied) unsupported(flags);
    auto ancestor = findNode(session.nodes, parent);
    if ((parent && !ancestor) || (!parent && !session.system && !session.nodes.empty()))
        return Status::fromExceptionCode(Status::EX_ILLEGAL_ARGUMENT);
    out->handle = sp<BBinder>::make();
    if (session.system && session.nodes.empty()) {
        session.bootstrap = this;
        session.owner = ipc->getCallingPid();
        session.root = out->handle;
        printf("display root pid=%d\n", session.owner);
    }
    out->layerName = String16(name.c_str());
    out->layerId = session.nextLayer++;
    out->transformHint = 0;
    Node node{};
    node.uid = session.system && uid == getuid() ? metadata.getInt32(gui::METADATA_OWNER_UID, uid)
                                                 : uid;
    node.detached = !ancestor && !privileged;
    node.handle = out->handle;
    node.container = type == C::eFXSurfaceContainer || type == C::eFXSurfaceEffect;
    node.opaque = flags & C::eOpaque;
    node.secure = flags & C::eSecure;
    node.skipScreenshot = flags & C::eSkipScreenshot;
    if (type == C::eFXSurfaceEffect && !(flags & C::eNoColorFill)) node.color = 0;
    node.state.id = out->layerId;
    node.state.parent = ancestor ? ancestor->state.id : 0;
    node.state.hidden = flags & C::eHidden;
    node.cursor = flags & C::eCursorWindow;
    printf("create id=%d parent=%llu name=%s\n", out->layerId,
           (unsigned long long)node.state.parent, name.c_str());
    if (setup) setup(node);
    session.nodes.push_back(std::move(node));
    return Status::ok();
}

Status Client::mirrorSurface(const sp<IBinder>& source, const sp<IBinder>& stopAt,
                             gui::CreateSurfaceResult* out) {
    uint64_t from, stop = 0;
    {
        std::lock_guard guard(session.lock);
        auto node = findNode(session.nodes, source);
        auto last = stopAt ? findNode(session.nodes, stopAt) : nullptr;
        if (!node || (stopAt && !last)) return Status::fromStatusT(NAME_NOT_FOUND);
        from = node->state.id;
        if (last) stop = last->state.id;
    }
    return create("MirrorRoot", gui::ISurfaceComposerClient::eFXSurfaceContainer, nullptr, {}, out,
                  [&](Node& node) {
                      node.mirror = from;
                      node.mirrorStop = stop;
                      node.detached = true;
                  });
}

Status Client::mirrorDisplay(int64_t display, gui::CreateSurfaceResult* out) {
    const auto uid = IPCThreadState::self()->getCallingUid();
    if (uid != AID_ROOT && uid != AID_GRAPHICS && uid != AID_SYSTEM && uid != AID_SHELL)
        return Status::fromStatusT(PERMISSION_DENIED);
    sp<IBinder> token;
    if (!session.compositor->getPhysicalDisplayToken(display, &token).isOk())
        return Status::fromStatusT(NAME_NOT_FOUND);
    return create("MirrorRoot", gui::ISurfaceComposerClient::eFXSurfaceContainer, nullptr, {}, out,
                  [](Node& node) {
                      node.mirrorStack = ui::DEFAULT_LAYER_STACK.id;
                      node.stack = UINT32_MAX; // off screen until the caller places it
                      node.detached = false;
                  });
}

using Change = layer_state_t;
bool stale(const Node& node, const layer_state_t& state) {
    const auto& data = state.bufferData;
    return (state.what & layer_state_t::eBufferChanged) && data && data->buffer &&
            data->hasBarrier && data->producerId < node.producer;
}

status_t validate(Nodes& nodes, const TransactionState& transaction, bool checkParents = true) {
    const uint64_t displayParent = initService && !nodes.empty() ? nodes.front().state.parent : 0;
    for (const auto& display : transaction.mDisplayStates) {
        const bool primary = session.compositor->ownsDisplay(display.token);
        // Transactions for a virtual display can arrive after its removal.
        if (!initService || (primary && (display.what & DisplayState::eSurfaceChanged)))
            return INVALID_OPERATION;
    }
    constexpr auto hints = ISurfaceComposer::eEarlyWakeupStart | ISurfaceComposer::eEarlyWakeupEnd |
                           ISurfaceComposer::eAnimation;
    if ((!initService && !transaction.mInputWindowCommands.empty()) ||
        !transaction.mBarriers.empty() || (!initService && !transaction.mIsAutoTimestamp) ||
        (transaction.mFlags & ~(ISurfaceComposer::eOneWay | hints)))
        return INVALID_OPERATION;
    constexpr uint64_t supported =
            Change::ePositionChanged | Change::eLayerChanged | Change::eReparent |
            Change::eFrameRateChanged | Change::eFrameRateCategoryChanged | Change::eAlphaChanged |
            Change::eCropChanged | Change::eLayerStackChanged |
            Change::eFrameRateSelectionPriority | Change::eFrameRateSelectionStrategyChanged |
            Change::eDefaultFrameRateCompatibilityChanged | Change::eColorSpaceAgnosticChanged |
            Change::eExtendedRangeBrightnessChanged | Change::eDesiredHdrHeadroomChanged |
            Change::eTrustedOverlayChanged |
            Change::eMetadataChanged | Change::eCachingHintChanged | Change::eApiChanged |
            Change::eFlagsChanged | Change::eBufferChanged | Change::eHasListenerCallbacksChanged |
            Change::eBufferReleaseChannelChanged | Change::eDestinationFrameChanged |
            Change::eBufferTransformChanged | Change::eTransformToDisplayInverseChanged |
            Change::eDataspaceChanged | Change::eSurfaceDamageRegionChanged |
            Change::eBufferCropChanged | Change::eAutoRefreshChanged | Change::eHdrMetadataChanged |
            Change::eProducerDisconnect;  // only resets frame stats in stock
    // Bound the retained copies as well as the per-buffer dimensions.
    size_t bytes = 0;
    for (const auto& node : nodes)
        if (node.pixels) bytes += node.pixels->bytes.size();
    std::set<uint64_t> seen;
    for (const auto& entry : transaction.mComposerStates) {
        const auto& c = entry.state;
        auto node = findNode(nodes, c.surface);
        if (!node) return NAME_NOT_FOUND;
        auto invalid = [&](const char* reason) {
            diagnostic("invalid %s on layer %llu delta=%llx\n", reason,
                       (unsigned long long)node->state.id, (unsigned long long)c.what);
            return BAD_VALUE;
        };
        if (!seen.insert(node->state.id).second) return invalid("duplicate state");
        if (stale(*node, c)) continue;
        constexpr uint64_t wm =
                Change::eInputInfoChanged | Change::eMatrixChanged | Change::eColorChanged |
                Change::eCornerRadiusChanged | Change::eShadowRadiusChanged |
                Change::eBackgroundBlurRadiusChanged | Change::eFixedTransformHintChanged |
                Change::eTransparentRegionChanged | Change::eRelativeLayerChanged |
                Change::eSidebandStreamChanged;
        constexpr uint64_t effects = Change::eEdgeExtensionChanged | Change::eStretchChanged |
                Change::eBlurRegionsChanged | Change::eClientDrawnCornerRadiusChanged |
                Change::eBorderSettingsChanged | Change::eBoxShadowSettingsChanged |
                Change::eBackgroundBlurScaleChanged | Change::eColorTransformChanged |
                Change::eBackgroundColorChanged | Change::eDropInputModeChanged;
        const uint64_t unknown = c.what & ~(supported | (initService ? wm | effects : 0));
        if (unknown && !initService) {
            diagnostic("unsupported layer delta=%llx\n", (unsigned long long)c.what);
            return INVALID_OPERATION;
        }
        // The rest are hints or HWC features. Failing the transaction would lose its other
        // changes, and can leave an opening app hidden.
        static std::atomic<uint64_t> reported = 0;
        if (unknown & ~reported.fetch_or(unknown))
            diagnostic("ignoring layer changes %llx\n", (unsigned long long)unknown);
        if (c.what & Change::eColorTransformChanged) node->tint = c.colorTransform;
        if (c.what & Change::eDropInputModeChanged)
            node->dropInput = c.dropInputMode == gui::DropInputMode::ALL;
        if (c.what & Change::eBackgroundColorChanged)
            node->background = vec4(c.bgColor.r, c.bgColor.g, c.bgColor.b, c.bgColor.a);
        if (c.what & Change::eStretchChanged) {
            node->stretch = c.stretchEffect;
            node->stretch.sanitize();
        }
        if (c.what & Change::eEdgeExtensionChanged) {
            const auto& e = c.edgeExtensionParameters;
            node->extend = (e.extendLeft ? LEFT : 0) | (e.extendRight ? RIGHT : 0) |
                    (e.extendTop ? TOP : 0) | (e.extendBottom ? BOTTOM : 0);
        }
        auto length = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.f, 1000.f) : 0.f; };
        if (c.what & Change::eShadowRadiusChanged) node->shadowRadius = length(c.shadowRadius);
        if (c.what & Change::eBoxShadowSettingsChanged) {
            node->boxShadows = c.boxShadowSettings;
            for (auto& shadow : node->boxShadows.boxShadows)
                shadow.blurRadius = length(shadow.blurRadius);
        }
        if (c.what & Change::eBorderSettingsChanged) {
            node->border = c.borderSettings;
            node->border.strokeWidth = length(node->border.strokeWidth);
        }
        if (c.what & Change::eBackgroundBlurRadiusChanged)
            node->blurRadius = std::clamp(int(c.backgroundBlurRadius), 0, 500);
        if (c.what & Change::eBackgroundBlurScaleChanged) node->blurScale = c.backgroundBlurScale;
        if (c.what & Change::eBlurRegionsChanged) node->blurRegions = c.blurRegions;
        if (c.what & Change::eHdrMetadataChanged) {
            const auto& hdr = c.hdrMetadata;
            node->maxNits = hdr.validTypes & HdrMetadata::CTA861_3
                    ? hdr.cta8613.maxContentLightLevel : 0;
            if (!(node->maxNits > 0) && (hdr.validTypes & HdrMetadata::SMPTE2086))
                node->maxNits = hdr.smpte2086.maxLuminance;
        }
        if (c.what & Change::eTrustedOverlayChanged) node->trust = c.trustedOverlay;
        if (c.what & Change::eMetadataChanged) {
            const uint32_t packed = c.metadata.getInt32(kCardBounds, 0);
            int width = packed >> 16, height = packed & 0xffff;
            if (width > 0 && width <= 4096 && height > 0 && height <= 4096)
                node->cardBounds = {width, height};
        }
        if (c.what & Change::eInputInfoChanged) node->input = c.getWindowInfo();
        if (c.what & Change::eRelativeLayerChanged) {
            const auto& relative = c.getRelativeLayerSurfaceControl();
            auto anchor = relative ? findNode(nodes, relative->getHandle()) : nullptr;
            node->relative = anchor ? anchor->state.id : 0;
            node->state.z = c.z;
        }
        if (c.what & Change::eCornerRadiusChanged) {
            const auto& r = c.cornerRadii;
            for (auto v : {r.topLeft, r.topRight, r.bottomLeft, r.bottomRight})
                if (!(v.x >= 0 && v.x <= 1e6f && v.y >= 0 && v.y <= 1e6f)) return invalid("corner radius");
            node->corners = r;
        }
        if (c.what & Change::eColorChanged) {
            auto channel = [](float x) { return uint32_t(std::lround(255 * std::clamp(x, 0.f, 1.f))); };
            float r = c.color.r, g = c.color.g, b = c.color.b;
            if (!(std::isfinite(r) && std::isfinite(g) && std::isfinite(b))) return invalid("color");
            if (r < 0 || g < 0 || b < 0) node->color.reset();
            else node->color = (channel(r) << 16) | (channel(g) << 8) | channel(b);
        }
        if (c.what & Change::eBufferReleaseChannelChanged) node->releases = c.bufferReleaseChannel;
        if (c.what & Change::eMatrixChanged) {
            const auto& m = c.matrix;
            float values[4] = {m.dsdx, m.dtdx, m.dtdy, m.dsdy};
            for (float v : values)
                if (!std::isfinite(v) || std::abs(v) > 1000) return invalid("matrix");
            node->transform.set(m.dsdx, m.dtdy, m.dtdx, m.dsdy);
        }
        auto validRect = [](const Rect& r) {
            for (int v : {r.left, r.top, r.right, r.bottom})
                if (v < -1000000 || v > 1000000) return false;
            return true;
        };
        if (windowMode && (c.what & Change::eDestinationFrameChanged)) {
            if (!validRect(c.destinationFrame)) return invalid("destination");
            node->destination = c.destinationFrame;
        }
        if (windowMode && (c.what & Change::eBufferCropChanged)) {
            if (!validRect(c.bufferCrop)) return invalid("buffer crop");
            node->bufferCrop = c.bufferCrop;
        }
        if (c.what & Change::eBufferTransformChanged) {
            // As in stock, other bits are harmless: camera apps send some.
            const auto known = c.bufferTransform & ui::Transform::ROT_INVALID
                    ? 0 : c.bufferTransform & uint32_t(ui::Transform::ROT_270);
            static uint32_t last = 0;
            if (known != c.bufferTransform && std::exchange(last, c.bufferTransform) != c.bufferTransform)
                diagnostic("layer %d transform %x taken as %x\n", node->state.id,
                           c.bufferTransform, known);
            if (known && !windowMode) return INVALID_OPERATION;
            node->bufferTransform = known;
        }
        if (c.what & Change::eTransformToDisplayInverseChanged)
            node->fixedToPanel = c.transformToDisplayInverse;
        if (c.what & Change::eFixedTransformHintChanged) {
            node->turn.reset();
            if (c.fixedTransformHint != ui::Transform::ROT_INVALID)
                node->turn = c.fixedTransformHint & uint32_t(ui::Transform::ROT_270);
        }
        if (!initService &&
            (((c.what & Change::eSidebandStreamChanged) && c.sidebandStream) ||
             ((c.what & Change::eTransformToDisplayInverseChanged) && c.transformToDisplayInverse) ||
             ((c.what & Change::eAutoRefreshChanged) && c.autoRefresh))) {
            diagnostic("unsupported stream or transform delta=%llx\n", (unsigned long long)c.what);
            return INVALID_OPERATION;
        }
        // The renderers convert whatever the host would show wrongly.
        if (c.what & Change::eDataspaceChanged) node->dataspace = c.dataspace;
        if (c.what & Change::eLayerStackChanged) {
            if (!initService && c.layerStack != ui::DEFAULT_LAYER_STACK) return INVALID_OPERATION;
            node->stack = c.layerStack.id;
        }
        if (c.what & Change::eAlphaChanged) {
            float alpha = c.color.a;
            if (!(alpha >= 0 && alpha <= 1)) return invalid("alpha");
            node->state.transparency = std::lround((1 - alpha) * 255);
        }
        if (c.what & Change::eCropChanged) {
            auto& l = node->state;
            l.cropped = !c.crop.isEmpty();
            if (l.cropped) {
                auto valid = [](float x) { return std::abs(x) <= 1000000; };
                if (!valid(c.crop.left) || !valid(c.crop.right) || !valid(c.crop.top) ||
                    !valid(c.crop.bottom))
                    return invalid("crop");
                l.left = std::floor(c.crop.left);
                l.top = std::floor(c.crop.top);
                l.right = std::ceil(c.crop.right);
                l.bottom = std::ceil(c.crop.bottom);
            }
        }
        if (c.what & Change::ePositionChanged) {
            auto valid = [](float x) { return std::abs(x) <= 8192; };
            if (!valid(c.x) || !valid(c.y)) return invalid("position");
            node->transform.set(c.x, c.y);
            node->state.x = std::lround(c.x);
            node->state.y = std::lround(c.y);
        }
        if (c.what & Change::eReparent) {
            const auto& parent = c.getParentSurfaceControlForChild();
            auto ancestor = parent ? findNode(nodes, parent->getHandle()) : nullptr;
            if (parent && !ancestor) return NAME_NOT_FOUND;
            node->state.parent = ancestor ? ancestor->state.id : 0;
            node->detached = !ancestor;
        }
        if (c.what & Change::eLayerChanged) {
            node->relative = 0;
            node->state.z = c.z;
        }
        if (c.what & Change::eFlagsChanged) {
            if ((c.mask &
                 ~(Change::eLayerSecure | Change::eCanOccludePresentation |
                   Change::eLayerIsDisplayDecoration | Change::eLayerHidden | Change::eLayerOpaque |
                   Change::eLayerSkipScreenshot | Change::eRecoverableFromBufferStuffing |
                   Change::eEnableBackpressure | Change::eIgnoreDestinationFrame)))
                return INVALID_OPERATION;
            if (c.mask & Change::eIgnoreDestinationFrame)
                node->ignoreDestination = c.flags & Change::eIgnoreDestinationFrame;
            if (c.mask & Change::eLayerOpaque) node->opaque = c.flags & Change::eLayerOpaque;
            if (c.mask & Change::eLayerHidden) node->state.hidden = c.flags & Change::eLayerHidden;
            // Secure layers show on the host as with the HWC; captures redact them.
            if (c.mask & Change::eLayerSecure) node->secure = c.flags & Change::eLayerSecure;
            if (c.mask & Change::eLayerSkipScreenshot)
                node->skipScreenshot = c.flags & Change::eLayerSkipScreenshot;
        }
        if (c.what & Change::eBufferChanged) {
            if (node->container) return invalid("buffer on container");
            if (!c.bufferData) return invalid("missing buffer data");
            if (c.bufferData->hasBarrier && !initService) return invalid("buffer barrier");
            const auto& buffer = c.bufferData->buffer;
            if (node->pixels) bytes -= node->pixels->bytes.size();
            if (!buffer) {
                node->pixels.reset();
                node->attachment.reset();
                continue;
            }
            // The host imports any format its gralloc can, and video decoders may
            // report no stride. The copy path reads RGBA only.
            const bool copyable = (buffer->getPixelFormat() == PIXEL_FORMAT_RGBA_8888 ||
                                   buffer->getPixelFormat() == PIXEL_FORMAT_RGBX_8888) &&
                    buffer->getStride() >= buffer->getWidth() &&
                    !(buffer->getUsage() & GraphicBuffer::USAGE_PROTECTED);
            if ((!windowMode && !copyable) || !buffer->getWidth() || !buffer->getHeight() ||
                buffer->getWidth() > 8192 || buffer->getHeight() > 8192) {
                diagnostic("buffer %ux%u stride=%u format=%x usage=%llx\n", buffer->getWidth(),
                           buffer->getHeight(), buffer->getStride(), buffer->getPixelFormat(),
                           (unsigned long long)buffer->getUsage());
                return invalid("buffer format, size or usage");
            }
            if (windowMode) continue;
            Rect full(buffer->getWidth(), buffer->getHeight());
            if ((c.what & Change::eBufferCropChanged) && !c.bufferCrop.isEmpty() &&
                c.bufferCrop != full)
                return INVALID_OPERATION;
            if ((c.what & Change::eDestinationFrameChanged) && c.destinationFrame.isValid() &&
                c.destinationFrame != full)
                return INVALID_OPERATION;
            bytes += size_t(buffer->getWidth()) * buffer->getHeight() * 4;
        }
    }
    if (bytes > 128 * 1024 * 1024) return NO_MEMORY;
    if (!checkParents) return OK;
    std::map<uint64_t, uint64_t> parents;
    for (const auto& node : nodes) parents.emplace(node.state.id, node.state.parent);
    // Shell can animate the entire windowing layer under its own wallpaper
    // leash. Keep that layer on the display and apply the other changes.
    if (displayParent && nodes.front().state.parent != displayParent) {
        auto& display = nodes.front().state;
        auto parent = display.parent;
        for (size_t depth = 0; parent && depth < nodes.size(); ++depth) {
            if (parent == display.id && depth) {
                parents[display.id] = display.parent = displayParent;
                break;
            }
            auto it = parents.find(parent);
            if (it == parents.end()) break;
            parent = it->second;
        }
    }
    for (const auto& node : nodes) {
        auto parent = node.state.parent;
        for (size_t depth = 0; parent; depth++) {
            auto it = parents.find(parent);
            if (depth >= nodes.size() || it == parents.end()) {
                std::string path;
                std::set<uint64_t> visited;
                for (auto id = node.state.id; id && visited.size() < 24; id = parents.at(id)) {
                    if (!path.empty()) path += " -> ";
                    path += std::to_string(id);
                    if (!visited.insert(id).second || !parents.count(id)) break;
                }
                diagnostic("invalid parent chain %s\n", path.c_str());
                return BAD_VALUE;
            }
            parent = it->second;
        }
    }
    return OK;
}

static status_t waitAcquire(const BufferData& data) {
    if (data.acquireFence) {
        if (initService) return data.acquireFence->wait(0);
        for (int attempt = 0;; ++attempt) {
            if (session.retiring) return DEAD_OBJECT;
            auto result = data.acquireFence->wait(20);
            if (result == OK) break;
            if (result != -ETIME && result != TIMED_OUT) return result;
            if (attempt == 49) return TIMED_OUT;
        }
    }
    return OK;
}

// The host takes no fence, so the producer must be done before it sees the buffer.
static status_t latchBuffer(Node& node, const BufferData& data) {
    auto status = waitAcquire(data);
    if (status != OK) return status;
    if (!windowMode) return readPixels(data.buffer, node.pixels, node.dataspace, node.maxNits);
    auto attachment = std::make_shared<Attachment>();
    attachment->buffer = data.buffer;
    attachment->id = data.generateReleaseCallbackId();
    attachment->listener = data.releaseBufferListener;
    attachment->channel = node.releases;
    std::erase_if(node.inUse, [](const auto& old) { return old.expired(); });
    attachment->frame = std::make_shared<const uint64_t>(attachment->id.framenumber);
    node.inUse.push_back(attachment->frame);
    node.attachment = std::move(attachment);
    return OK;
}

void complete(const std::vector<ListenerCallbacks>& listeners, nsecs_t latch,
              const std::vector<SurfaceStats>& surfaces = {}) {
    for (const auto& callbacks : listeners) {
        ListenerStats stats;
        stats.listener = callbacks.transactionCompletedListener;
        stats.transactionStats.emplace_back(callbacks.callbackIds);
        stats.transactionStats.back().latchTime = latch;
        stats.transactionStats.back().surfaceStats = surfaces;
        auto listener = interface_cast<ITransactionCompletedListener>(stats.listener);
        if (listener) listener->onTransactionCompleted(std::move(stats));
    }
}

// Serialize real and deferred latches under session.lock, before waking the worker.
void stageBatch() {
    const auto now = systemTime();
    for (auto& item : session.batch) {
        if (item.callbacks.empty()) continue;
        item.latch = now;
        session.staged.push_back(std::move(item));
    }
    session.batch.clear();
}

// BLAST reclaims all buffers before the completed frame, even one the host still
// shows. Name the oldest such frame instead.
std::vector<SurfaceStats> withoutReclaim(const Completion& item) {
    auto surfaces = item.surfaces;
    for (size_t i = 0; i < item.inUse.size(); ++i)
        for (const auto& weak : item.inUse[i])
            if (auto old = weak.lock()) {
                auto& frame = surfaces[i].eventStats.frameNumber;
                frame = std::min(frame, *old);
            }
    return surfaces;
}

// Commit callbacks can run immediately. Completion follows the host's release of
// all older buffers, but not for long: the host keeps the buffer of a covered window, and
// its transaction can hold other apps too.
void finish() {
    constexpr nsecs_t patience = 100000000;
    std::lock_guard guard(session.callbackLock);
    {
        std::lock_guard lock(session.lock);
        session.completing.splice(session.completing.end(), session.staged);
    }
    std::set<IBinder*> blocked;
    const auto now = systemTime();
    nsecs_t next = 0;
    std::erase_if(session.completing, [&](Completion& item) {
        const auto& surfaces = item.surfaces;
        bool waiting = std::any_of(item.inUse.begin(), item.inUse.end(), [](const auto& buffers) {
            return buffers.size() > 1 && std::any_of(buffers.begin(), buffers.end() - 1,
                                                     [](const auto& old) { return !old.expired(); });
        });
        for (const auto& surface : surfaces)
            waiting |= blocked.count(surface.surfaceControl.get());
        const bool late = waiting && !item.mustWait && now >= item.latch + patience;
        for (auto& cb : item.callbacks) {
            auto commit = cb.filter(CallbackId::Type::ON_COMMIT);
            if (commit.callbackIds.empty()) continue;
            complete({commit}, item.latch, surfaces);
            cb = cb.filter(CallbackId::Type::ON_COMPLETE);
        }
        std::erase_if(item.callbacks, [](const auto& cb) { return cb.callbackIds.empty(); });
        if (item.callbacks.empty()) return true;
        if (!waiting || late) {
            complete(item.callbacks, item.latch, late ? withoutReclaim(item) : surfaces);
            return true;
        }
        for (const auto& surface : surfaces) blocked.insert(surface.surfaceControl.get());
        if (!item.mustWait && !next) next = item.latch + patience;
        return false;
    });
    if (session.completeBy.exchange(next) != next && next) session.changed.notify_one();
    session.peakWaiting = std::max(session.peakWaiting, session.completing.size());
}

// Caller holds session.lock. Older organizers only send a crop.
std::map<uint64_t, extent> viewports(const Nodes& nodes) {
    std::map<uint64_t, extent> areas;
    for (const auto& [id, card] : session.cards) {
        auto root = std::find_if(nodes.begin(), nodes.end(),
                                 [&](const Node& n) { return n.state.id == card.root; });
        if (root == nodes.end()) continue;
        auto size = displaySize;
        const auto& layer = root->state;
        if (root->cardBounds.width)
            size = root->cardBounds;
        else if (layer.cropped && layer.right > 0 && layer.bottom > 0 &&
                 layer.right <= 4096 && layer.bottom <= 4096)
            size = {layer.right, layer.bottom};
        areas.emplace(card.root, size);
    }
    return areas;
}

// Screenshots run on one thread: readback keeps an EGL context per thread.
class CaptureThread {
    std::mutex lock;
    std::condition_variable changed;
    std::deque<std::function<void()>> queued;
    std::thread worker;

  public:
    void post(std::function<void()> work) {
        std::lock_guard guard(lock);
        if (!worker.joinable())
            worker = std::thread([this] {
                for (;;) {
                    std::unique_lock guard(lock);
                    changed.wait(guard, [&] { return !queued.empty(); });
                    auto work = std::move(queued.front());
                    queued.pop_front();
                    guard.unlock();
                    work();
                }
            });
        queued.push_back(std::move(work));
        changed.notify_one();
    }
} captureThread;

bool mayCapture(const gui::CaptureArgs& args) {
    auto ipc = IPCThreadState::self();
    const auto uid = ipc->getCallingUid();
    const auto pid = ipc->getCallingPid();
    using Mode = gui::SecureLayerMode;
    if (args.secureLayerMode != Mode::Capture && args.secureLayerMode != Mode::Redact &&
        args.secureLayerMode != Mode::Error) return false;
    if (uid == getuid() || uid == AID_GRAPHICS || uid == AID_ROOT) return true;
    if (args.secureLayerMode == Mode::Capture &&
        !PermissionCache::checkPermission(String16("android.permission.CAPTURE_BLACKOUT_CONTENT"),
                                          pid, uid)) return false;
    return args.uid == int32_t(uid) ||
            PermissionCache::checkPermission(String16("android.permission.READ_FRAME_BUFFER"), pid, uid);
}

gui::ScreenCaptureResults captureLayer(const sp<IBinder>& handle, bool childrenOnly,
                                       const gui::CaptureArgs& args, extent output) {
    Nodes nodes;
    extent display;
    std::map<uint64_t, extent> areas;
    {
        std::lock_guard guard(session.lock);
        nodes = session.nodes;
        display = displaySize;
        areas = viewports(nodes);
    }
    return captureSnapshot(std::move(nodes), display, areas, handle, childrenOnly, args, output);
}

void reportInput(const Nodes& nodes, const InputWindowCommands& commands) {
    extent display;
    std::map<uint64_t, extent> areas;
    {
        std::lock_guard guard(session.lock);
        areas = viewports(nodes);
        display = displaySize;
    }
    std::vector<std::shared_ptr<Output>> outputs;
    {
        std::lock_guard guard(session.lock);
        for (auto& [token, output] : session.outputs) outputs.push_back(output);
    }
    auto windows = LayerTree(nodes, display, areas).inputWindows();
    std::vector<gui::DisplayInfo> displays;
    for (auto& output : outputs) {
        const auto state = output->state();
        if (!state.receivesInput || state.stack == ui::DEFAULT_LAYER_STACK.id) continue;
        const auto area = state.area();
        auto more = LayerTree(nodes, area, {}, state.stack).inputWindows();
        windows.insert(windows.end(), std::make_move_iterator(more.begin()),
                       std::make_move_iterator(more.end()));
        auto& info = displays.emplace_back();
        info.displayId = ui::LogicalDisplayId(int32_t(state.stack));
        info.logicalWidth = area.width;
        info.logicalHeight = area.height;
        info.transform = state.projection().inverse();
    }
    session.compositor->publishWindows(std::move(windows), std::move(displays));
    if (!commands.getFocusRequests().empty()) {
        auto input = interface_cast<os::IInputFlinger>(
                defaultServiceManager()->checkService(String16("inputflinger")));
        if (input)
            for (auto& request : commands.getFocusRequests()) input->setFocusedWindow(request);
    }
    for (auto& listener : commands.getListeners()) listener->onWindowInfosReported();
}

void prepare(Nodes nodes, TransactionState transaction, status_t status) {
    std::vector<SurfaceStats> surfaces;
    bool boundsChanged = false;
    updatePanelTurns(nodes);
    for (auto& entry : transaction.mComposerStates) {
        auto& c = entry.state;
        if (!(c.what & Change::eBufferChanged)) continue;
        auto& data = *c.bufferData;
        if (!data.buffer) {
            boundsChanged = true;
            continue;
        }
        if (session.retiring) status = DEAD_OBJECT;
        auto node = findNode(nodes, c.surface);
        const bool superseded = node && stale(*node, c);
        if (status == OK && !superseded) {
            if (node->attachment) node->attachment->superseded = true;
            auto before = contentSize(*node);
            status = latchBuffer(*node, data);
            boundsChanged |= before != contentSize(*node);
            if (initService && node->frame == 0)
                __android_log_print(ANDROID_LOG_INFO, "Wayflinger",
                                    "first buffer id=%llu status=%d\n",
                                    (unsigned long long)node->state.id, status);
        }
        if (status == OK && !superseded) {
            auto now = systemTime();
            const auto next = waydroid::vsync.next(now);
            const nsecs_t period = waydroid::vsync.period;
            FrameEventHistoryStats history(data.frameNumber, node->frame, Fence::NO_FENCE,
                                           CompositorTiming(next, period, 0, period), now,
                                           now);
            surfaces.emplace_back(c.surface, now, Fence::NO_FENCE, 0, waydroid::maxAcquired, std::nullopt, history,
                                  ReleaseCallbackId::INVALID_ID);
            const auto frame = data.flags.test(BufferData::BufferDataChange::frameNumberChanged)
                    ? data.frameNumber : node->frame + 1;
            if (data.producerId > node->producer ||
                (data.producerId == node->producer && frame > node->frame)) {
                node->producer = data.producerId;
                node->frame = frame;
            }
        }
        // An attachment returns the buffer once nothing presents it any more.
        if (status == OK && !superseded && windowMode) continue;
        auto fence = (status == OK && !superseded) || !data.acquireFence ? Fence::NO_FENCE
                                                                         : data.acquireFence;
        auto id = data.generateReleaseCallbackId();
        if (data.releaseBufferListener)
            data.releaseBufferListener->onReleaseBuffer(id, fence, waydroid::maxAcquired, false);
        if (node && node->releases) {
            auto result = node->releases->writeReleaseFence(id, fence, waydroid::maxAcquired);
            if (result != OK && result != -EPIPE && result != -ECONNRESET)
                diagnostic("buffer release channel error %d\n", result);
        }
    }
    auto& listeners = transaction.mCallbacks.mFlattenedListenerCallbacks;
    // libgui repeats each listener on every affected layer.
    for (const auto& entry : transaction.mComposerStates) {
        for (const auto& cb : entry.state.listeners) {
            if (std::find(listeners.begin(), listeners.end(), cb) == listeners.end())
                listeners.push_back(cb);
        }
    }
    if (status != OK) {
        if (status != DEAD_OBJECT) diagnostic("transaction failed: %d\n", status);
        complete(listeners, -1);
        std::lock_guard guard(session.lock);
        session.phase = session.batch.empty() ? Session::Idle : Session::Ready;
        if (!session.batch.empty()) eventfd_write(session.wake, 1);
        return;
    }
    constexpr uint64_t geometry = Change::eInputInfoChanged | Change::ePositionChanged |
            Change::eLayerChanged | Change::eRelativeLayerChanged | Change::eFlagsChanged |
            Change::eAlphaChanged | Change::eTrustedOverlayChanged | Change::eReparent |
            Change::eCropChanged | Change::eMatrixChanged | Change::eDestinationFrameChanged |
            Change::eBufferTransformChanged | Change::eMetadataChanged;
    if (initService && (boundsChanged || !transaction.mDisplayStates.empty() || !transaction.mInputWindowCommands.empty() ||
                        std::any_of(transaction.mComposerStates.begin(), transaction.mComposerStates.end(),
                                    [&](const auto& entry) { return entry.state.what & geometry; })))
        reportInput(nodes, transaction.mInputWindowCommands);
    for (const auto& change : transaction.mDisplayStates) {
        std::shared_ptr<Output> output;
        {
            std::lock_guard guard(session.lock);
            auto it = session.outputs.find(change.token);
            if (it != session.outputs.end()) output = it->second;
        }
        if (output) output->set(change);
    }
    {
        std::lock_guard guard(session.lock);
        // Creation can append children while the worker waits on a fence.
        std::move(nodes.begin(), nodes.end(), session.nodes.begin());
        for (auto& [token, output] : session.outputs) output->invalidate();
        sampler.invalidate();
        if (session.batch.empty()) {
            auto delay = std::chrono::milliseconds(session.redraw ? 17 : 120);
            session.deadline = std::chrono::steady_clock::now() + delay;
        }
        // Keep a stalled producer bounded by its own BufferQueue slots.
        // Otherwise it can recycle skipped frames while ON_COMPLETE piles up.
        auto& item = session.batch.emplace_back();
        item.callbacks = std::move(listeners);
        item.surfaces = std::move(surfaces);
        if (windowMode && !item.callbacks.empty()) {
            for (const auto& surface : item.surfaces) {
                auto& inUse = item.inUse.emplace_back();
                auto* node = findNode(session.nodes, surface.surfaceControl);
                if (!node) continue;
                inUse = node->inUse;
                if (node->attachment && !node->attachment->listener) {
                    item.current.push_back(node->attachment);
                    item.mustWait = true;
                }
            }
        }
        session.phase = Session::Ready;
    }
    eventfd_write(session.wake, 1);
}

// BLAST hands a resize frame to Shell on a different apply token. Its last
// one-way frame may still be in flight. Let other tokens make progress.
bool ready(const Pending& pending, Clock::time_point now, Clock::time_point& wake) {
    using namespace std::chrono_literals;
    if (!pending.state.mIsAutoTimestamp) {
        const auto desired = pending.state.mDesiredPresentTime;
        const auto time = systemTime();
        const auto next = waydroid::vsync.next(time);
        // Like SurfaceFlinger, ignore timestamps more than a second ahead.
        if (desired >= next && desired < next + 1000000000LL) {
            const auto tick = waydroid::vsync.at(waydroid::vsync.index(desired));
            wake = std::min(wake, now + std::chrono::nanoseconds(tick - time));
            return false;
        }
    }
    for (const auto& entry : pending.state.mComposerStates) {
        const auto& c = entry.state;
        const auto& data = c.bufferData;
        if (!(c.what & Change::eBufferChanged) || !data || !data->buffer) continue;
        if (data->hasBarrier) {
            auto node = findNode(session.nodes, c.surface);
            if (!node || stale(*node, c)) continue;
            const auto limit = pending.received + 4s;
            if (node->frame < data->barrierFrameNumber && now < limit) {
                wake = std::min(wake, limit);
                return false;
            }
        }
        if (data->acquireFence && now < pending.received + 1s &&
            data->acquireFence->getStatus() == Fence::Status::Unsignaled) {
            wake = std::min(wake, now + 500us);
            return false;
        }
    }
    return true;
}

auto nextPending(Clock::time_point now, Clock::time_point& wake) {
    if (!initService) return session.pending.begin();
    std::set<IBinder*> blocked;
    for (auto it = session.pending.begin(); it != session.pending.end(); ++it) {
        if (blocked.count(it->token.get())) continue;
        if (ready(*it, now, wake)) return it;
        blocked.insert(it->token.get());
    }
    return session.pending.end();
}

void workerLoop() {
    std::unique_lock guard(session.lock);
    for (;;) {
        auto next = session.pending.end();
        if (!session.closing && !session.retiring) {
            auto now = Clock::now();
            bool batching = initService && session.phase == Session::Ready;
            if (batching && now >= session.deadline) {
                stageBatch();
                session.phase = Session::Idle;
                session.redraw = true;
                session.deferred++;
                guard.unlock();
                finish();
                guard.lock();
                continue;
            }
            auto wake = batching ? session.deadline : Clock::time_point::max();
            if (const auto by = session.completeBy.load()) {
                const auto left = by - systemTime();
                if (left <= 0) {
                    session.completeBy = 0;
                    guard.unlock();
                    finish();
                    guard.lock();
                    continue;
                }
                wake = std::min(wake, now + std::chrono::nanoseconds(left));
            }
            if (session.phase == Session::Idle || (batching && session.batch.size() < 64))
                next = nextPending(now, wake);
            if (next == session.pending.end()) {
                if (wake == Clock::time_point::max()) session.changed.wait(guard);
                else session.changed.wait_until(guard, wake);
                continue;
            }
        }
        if (session.closing) return;
        if (session.retiring) {
            auto pending = std::move(session.pending);
            session.pending.clear();
            auto batch = std::move(session.batch);
            session.batch.clear();
            auto token = std::move(session.token);
            auto death = std::move(session.death);
            session.nodes.clear();
            session.cards.clear();
            session.fullUi = true;
            session.redraw = false;
            session.root.clear();
            auto caches = std::move(session.caches);
            session.caches.clear();
            session.owner = -1;
            session.phase = Session::Idle;
            guard.unlock();
            for (auto& [key, cache] : caches)
                key->unlinkToDeath(cache.death);
            caches.clear();
            if (token) token->unlinkToDeath(death);
            for (const auto& item : batch) complete(item.callbacks, -1);
            for (auto& state : pending) prepare({}, std::move(state.state), DEAD_OBJECT);
            guard.lock();
            session.clearRequested = true;
            session.retiring = false;
            puts("task retired");
            eventfd_write(session.wake, 1);
            continue;
        }
        collectDetached();
        session.phase = Session::Preparing;
        auto nodes = session.nodes;
        auto transaction = std::move(next->state);
        session.pending.erase(next);
        guard.unlock();
        // Rebase on the last successful frame, even after a failed fence wait.
        auto status = validate(nodes, transaction);
        prepare(std::move(nodes), std::move(transaction), status);
        guard.lock();
    }
}

class Legacy final : public BnSurfaceComposer {
  public:
    status_t onTransact(uint32_t code, const Parcel& data, Parcel* reply, uint32_t flags) override {
        if (code >= RegisterCard && code <= SetCardOrientations) return updateCard(code, data);
        if (code == 1015 && initService) return setColorMatrix(data);
        // ColorDisplayService asks whether the display is colour managed; stock says yes.
        if (code == 1030 && data.enforceInterface(ISurfaceComposer::descriptor)) {
            reply->writeBool(true);
            return NO_ERROR;
        }
        if (code != IBinder::DUMP_TRANSACTION && code != SET_TRANSACTION_STATE &&
            code != GET_SCHEDULING_POLICY)
            unsupported(code);
        return BnSurfaceComposer::onTransact(code, data, reply, flags);
    }

    status_t dump(int fd, const Vector<String16>& args) override {
        if (IPCThreadState::self()->getCallingUid() != 0) return PERMISSION_DENIED;
        if (args.size() == 2 && args[0] == String16("--drop-connection")) {
            dropConnection(atoi(String8(args[1]).c_str()));
            eventfd_write(session.wake, 1);
            return OK;
        }
        if (args.size() == 2 && args[0] == String16("--stall-card")) {
            stallCard(atoi(String8(args[1]).c_str()));
            eventfd_write(session.wake, 1);
            return OK;
        }
        Nodes nodes;
        std::map<int32_t, HostCard> cards;
        std::map<uint64_t, extent> areas;
        uint64_t submitted, deferred;
        bool redraw;
        size_t pending;
        bool colorTransform;
        std::vector<std::shared_ptr<Output>> outputs;
        {
            std::lock_guard guard(session.lock);
            for (auto& [token, output] : session.outputs) outputs.push_back(output);
            nodes = session.nodes;
            cards = session.cards;
            areas = viewports(nodes);
            submitted = session.submitted;
            deferred = session.deferred;
            redraw = session.redraw;
            pending = session.pending.size();
            colorTransform = session.colorMatrix != mat4{};
        }
        dprintf(fd, "presentation=%s frames submitted=%llu deferred=%llu redraw=%d pending=%zu\n",
                presentation, (unsigned long long)submitted,
                (unsigned long long)deferred, redraw, pending);
        dprintf(fd, "displayColorTransform=%d\n", colorTransform);
        {
            std::lock_guard guard(session.callbackLock);
            dprintf(fd, "waitingForRelease=%zu\n", session.completing.size());
            dprintf(fd, "peakWaitingForRelease=%zu\n", session.peakWaiting);
        }
        for (auto& output : outputs) dprintf(fd, "%s\n", output->describe().c_str());
        outputs.clear();
        std::map<uint64_t, const Node*> layers;
        for (const auto& node : nodes) layers.emplace(node.state.id, &node);
        for (const auto& [id, card] : cards) {
            size_t members = 0;
            for (const auto& node : nodes) {
                const Node* ancestor = &node;
                for (size_t depth = 0; ancestor && depth < nodes.size(); ++depth) {
                    if (ancestor->detached) break;
                    if (ancestor->state.id == card.root) {
                        ++members;
                        break;
                    }
                    auto parent = layers.find(ancestor->state.parent);
                    ancestor = parent == layers.end() ? nullptr : parent->second;
                }
            }
            const auto area = areas[card.root];
            const auto& state = card.status;
            dprintf(fd, "card=%d root=%llu package=%s members=%zu host=%dx%d viewport=%dx%d "
                    "mapped=%d active=%d suspended=%d losses=%llu gles=%llu shm=%llu frames=%llu\n", id,
                    (unsigned long long)card.root, String8(card.package).c_str(), members,
                    state.logical.width, state.logical.height, area.width, area.height,
                    state.mapped, state.active, state.suspended, (unsigned long long)state.losses,
                    (unsigned long long)state.gles, (unsigned long long)state.shm,
                    (unsigned long long)state.frames);
        }
        for (const auto& n : nodes) {
            const auto& l = n.state;
            dprintf(fd,
                    "%llu parent=%llu z=%d relative=%llu pos=%d,%d hidden=%d detached=%d transparency=%u "
                    "input=%d app=%d type=%d crop=%dx%d buffer=%dx%d\n",
                    (unsigned long long)l.id, (unsigned long long)l.parent, l.z,
                    (unsigned long long)n.relative, l.x, l.y, l.hidden,
                    n.detached, l.transparency, n.input.has_value(),
                    n.input && n.input->applicationInfo.token,
                    n.input ? int(n.input->layoutParamsType) : 0,
                    l.cropped ? l.right - l.left : 0, l.cropped ? l.bottom - l.top : 0,
                    contentSize(n) ? contentSize(n)->width : 0,
                    contentSize(n) ? contentSize(n)->height : 0);
        }
        return OK;
    }

  private:
    status_t setColorMatrix(const Parcel& data) {
        auto uid = IPCThreadState::self()->getCallingUid();
        if ((uid != AID_SYSTEM && uid != AID_ROOT) ||
            !data.enforceInterface(ISurfaceComposer::descriptor)) return PERMISSION_DENIED;
        int32_t enabled;
        mat4 matrix;
        if (data.readInt32(&enabled) != OK || (enabled != 0 && enabled != 1)) return BAD_VALUE;
        if (enabled) {
            for (int col = 0; col < 4; ++col) {
                for (int row = 0; row < 4; ++row) {
                    float v;
                    if (data.readFloat(&v) != OK || !std::isfinite(v) || std::abs(v) > 32 ||
                        (row == 3 && std::abs(v - (col == 3)) > 1e-4f)) return BAD_VALUE;
                    matrix[col][row] = v;
                }
            }
        }
        if (data.dataAvail()) return BAD_VALUE;
        std::lock_guard guard(session.lock);
        if (session.colorMatrix != matrix) {
            session.colorMatrix = matrix;
            session.redraw = true;
            eventfd_write(session.wake, 1);
        }
        return OK;
    }

    status_t updateCard(uint32_t code, const Parcel& data) {
        if (!windowMode) return UNKNOWN_TRANSACTION;
        if (IPCThreadState::self()->getCallingUid() != 1000 ||
            !data.enforceInterface(kCardInterface)) return PERMISSION_DENIED;
        int32_t cardId, layerId;
        if (data.readInt32(&cardId) != OK) return BAD_VALUE;
        if (code == SetFullUi) {
            if ((cardId != 0 && cardId != 1) || data.dataAvail()) return BAD_VALUE;
            std::lock_guard guard(session.lock);
            session.fullUi = cardId;
            session.redraw = true;
            eventfd_write(session.wake, 1);
            return OK;
        }
        if (data.readInt32(&layerId) != OK || cardId <= 0 || layerId <= 0) return BAD_VALUE;
        String16 package;
        if (code == RegisterCard &&
            (data.readString16(&package) != OK || package.size() == 0 || package.size() > 255))
            return BAD_VALUE;
        auto owner = code == RegisterCard ? data.readStrongBinder() : nullptr;
        if (code == RegisterCard && (!owner || !owner->remoteBinder())) return BAD_VALUE;
        uint32_t orientations = 0;
        if (code == SetCardOrientations &&
            (data.readUint32(&orientations) != OK || orientations > 15)) return BAD_VALUE;
        if (data.dataAvail()) return BAD_VALUE;

        std::lock_guard guard(session.lock);
        if (session.closing) return DEAD_OBJECT;
        auto existing = session.cards.find(cardId);
        if (code != RegisterCard) {
            if (existing == session.cards.end() || existing->second.root != uint64_t(layerId))
                return OK;
            if (code == UnregisterCard) session.cards.erase(existing);
            else if (code == RaiseCard) existing->second.raise = true;
            else existing->second.orientations = orientations;
            session.redraw = true;
            eventfd_write(session.wake, 1);
            return OK;
        }
        if (existing != session.cards.end())
            return existing->second.root == uint64_t(layerId) &&
                            existing->second.package == package && existing->second.owner == owner
                    ? OK : ALREADY_EXISTS;
        // NO_MEMORY would surface in system_server as an uncaught OutOfMemoryError.
        if (session.cards.size() >= 256) return INVALID_OPERATION;
        for (const auto& entry : session.cards)
            if (entry.second.root == uint64_t(layerId)) return ALREADY_EXISTS;
        auto root = std::find_if(session.nodes.begin(), session.nodes.end(), [&](const Node& node) {
            if (node.state.id != uint64_t(layerId) || !node.container || node.detached)
                return false;
            auto handle = node.handle.promote();
            return handle && handle != session.root;
        });
        if (root == session.nodes.end()) return NAME_NOT_FOUND;
        session.cards.emplace(cardId, HostCard{root->state.id, std::move(package), owner});
        session.fullUi = false;
        session.redraw = true;
        eventfd_write(session.wake, 1);
        return OK;
    }

  public:

    status_t setTransactionState(TransactionState&& state, const sp<IBinder>& applyToken) override {
        bool privileged = privilegedClient();
        std::lock_guard guard(session.lock);
        auto ipc = IPCThreadState::self();
        if (session.closing) return DEAD_OBJECT;
        if (session.retiring || !session.root) return PERMISSION_DENIED;
        const auto uid = ipc->getCallingUid();
        bool eviction = !state.mUncacheBuffers.empty() && state.mComposerStates.empty() &&
                        state.mCallbacks.mFlattenedListenerCallbacks.empty();
        if (!session.system) {
            if (uid != getuid() ||
                (ipc->getCallingPid() != session.owner && !(eviction && !ipc->getCallingPid())))
                return PERMISSION_DENIED;
        } else if (!privileged) {
            if (!state.mDisplayStates.empty() || !state.mInputWindowCommands.empty()) {
                diagnostic("denied display or input commands uid=%u\n", uid);
                return PERMISSION_DENIED;
            }
            // As in stock SurfaceFlinger, holding a handle authorizes the change: WM hands
            // leashes to Shell and Launcher. Drop only the privileged fields.
            for (auto& entry : state.mComposerStates) {
                if (!findNode(session.nodes, entry.state.surface)) {
                    diagnostic("denied unknown layer uid=%u\n", uid);
                    return PERMISSION_DENIED;
                }
                entry.state.what &= ~uint64_t(Change::eInputInfoChanged |
                                              Change::eTrustedOverlayChanged |
                                              Change::eDropInputModeChanged);
            }
        }
        const size_t outstanding = session.pending.size() + session.batch.size() +
                                   (session.phase == Session::Preparing);
        if (initService && state.mComposerStates.empty() && state.mDisplayStates.empty() &&
            state.mInputWindowCommands.empty() && state.mCallbacks.mFlattenedListenerCallbacks.empty() &&
            state.mUncacheBuffers.empty() && state.mBarriers.empty())
            return OK;
        // Clients send each buffer once. Keep it even if the transaction is refused below,
        // or every later frame with it is lost too.
        CacheUpdates updates;
        bool missing = false;
        auto status = resolveBuffers(state, updates, missing);
        if (status == OK) status = commitBuffers(updates);
        if (status == OK && missing) status = NAME_NOT_FOUND;
        if (status != OK) {
            diagnostic("cache resolve %d\n", status);
            return status;
        }
        // The queue is shared. Leave room for WM when one app fills it.
        const size_t limit = !initService ? 9 : privileged ? 1024 : 128;
        if (!eviction && outstanding >= limit) {
            diagnostic("transaction queue full uid=%u layers=%zu first=%llx batch=%zu\n", uid,
                       state.mComposerStates.size(),
                       state.mComposerStates.empty() ? 0ULL :
                               (unsigned long long)state.mComposerStates.front().state.what,
                       session.batch.size());
            return WOULD_BLOCK;
        }
        Nodes next = session.nodes;
        // A pending transition can move an animation leash out of its old
        // subtree. Check the final parent graph when rebasing on the worker.
        bool inFlight = !session.pending.empty() || session.phase == Session::Preparing;
        status = validate(next, state, !initService || !inFlight);
        if (status != OK) {
            diagnostic("rejected transaction %d flags=%x\n", status, state.mFlags);
            unsupported(SET_TRANSACTION_STATE);
            return status;
        }
        // Queued transactions hold strong buffer references across evictions.
        if (eviction) return OK;
        session.pending.push_back({std::move(state), applyToken});
        session.changed.notify_one();
        return OK;
    }
};


void renderDisplay(const scene* host, uint32_t* output) {
    scene display = *host;
    mat4 matrix;
    {
        std::lock_guard guard(session.lock);
        display.size = displaySize;
        matrix = session.colorMatrix;
    }
    scene_render_fit(&display, output, host->size);
    applyColorMatrix(output, host->size, matrix);
}

int update(scene* s) {
    static uint64_t generation = 0;
    std::lock_guard guard(session.lock);
    if (session.retiring) return -EAGAIN;
    if (session.clearRequested) {
        session.clearRequested = false;
        generation = 0;
        transaction empty{s->task, s->generation, s->serial + 1, nullptr, 0};
        return scene_commit(s, &empty);
    }
    if (!session.redraw && session.phase != Session::Ready &&
        (session.nodes.empty() || !generation || generation == s->generation))
        return -EAGAIN;
    std::vector<layer> layers;
    for (auto& node : session.nodes) {
        auto l = node.state;
        l.hidden |= node.detached;
        l.size = initService ? displaySize : s->size;
        if (auto pixels = node.pixels) {
            l.size = pixels->size;
            l.image = snapshot(pixels);
        }
        layers.push_back(l);
    }
    transaction t{s->task, s->generation, s->serial + 1, layers.data(), layers.size()};
    int status = scene_commit(s, &t);
    for (auto& l : layers) image_unref(l.image);
    if (status != OK) return status;
    session.redraw = false;
    if (session.phase == Session::Ready) session.phase = Session::Latched;
    generation = s->generation;
    return status;
}

int collectPlanes(std::vector<DirectWindow>& windows) {
    std::lock_guard guard(session.lock);
    if (session.retiring) return -EAGAIN;
    if (session.clearRequested) {
        session.clearRequested = false;
        windows = {{0, {}, displaySize, {}, {}}};
        return 0;
    }
    if (!session.redraw && session.phase != Session::Ready) return -EAGAIN;
    windows.clear();
    auto areas = viewports(session.nodes);
    LayerTree tree(session.nodes, displaySize, areas);
    for (auto& [id, card] : session.cards) {
        auto area = areas.find(card.root);
        if (area == areas.end()) continue;
        auto& window = windows.emplace_back(
                DirectWindow{id, String8(card.package).c_str(), area->second, {}, {}});
        tree.gather(window, card.root);
        // Held until there is a window. A hidden card has one but no content.
        window.raise = card.raise;
        window.orientations = card.orientations;
        if (!window.planes.empty() || card.status.mapped) card.raise = false;
    }
    if (windows.empty() && session.fullUi && session.requested) {
        auto& window = windows.emplace_back(DirectWindow{0, {}, displaySize, {}, {}});
        tree.gather(window);
    }
    for (auto& window : windows) window.colorMatrix = session.colorMatrix;
    session.redraw = false;
    if (session.phase == Session::Ready) session.phase = Session::Latched;
    return 0;
}

bool dispatch() {
    eventfd_t count;
    if (eventfd_read(session.wake, &count) < 0) return false;
    finish();
    return true;
}

void setDisplaySizeProps() {
    __system_property_set("waydroid.display_width", std::to_string(displaySize.width - 1).c_str());
    __system_property_set("waydroid.display_height", std::to_string(displaySize.height - 1).c_str());
}

// A card that does not fit the display grows it, or replaces it when its
// orientation differs (rotation), as the HWC does; areas cannot exceed it.
// exact also shrinks it.
void fitDisplay(extent card, bool exact) {
    if (card.width <= 1 || card.height <= 1) return;
    extent next;
    {
        std::lock_guard guard(session.lock);
        auto current = displaySize;
        if (card.width == current.width && card.height == current.height) return;
        if (!exact && card.width <= current.width && card.height <= current.height) return;
        next = card;
        if (!exact && (card.width > card.height) == (current.width > current.height))
            next = {std::max(card.width, current.width), std::max(card.height, current.height)};
        displaySize = next;
    }
    __android_log_print(ANDROID_LOG_INFO, "Wayflinger", "display resized to %dx%d", next.width,
                        next.height);
    setDisplaySizeProps();
    session.compositor->resize(next.width, next.height);
    eventfd_write(session.wake, 1);
}

void hostRefresh(int64_t period, int64_t seen) {
    if (period) session.compositor->setPeriod(period);
    if (seen) waydroid::vsync.observe(seen);
}

void sendCardEvent(const sp<IBinder>& owner, int32_t id, CardEvent event, extent size,
                   bool turned) {
    Parcel data;
    data.writeInterfaceToken(kCardInterface);
    data.writeInt32(id);
    data.writeInt32(size.width);
    data.writeInt32(size.height);
    data.writeInt32(turned);
    auto status = owner->transact(IBinder::FIRST_CALL_TRANSACTION + uint32_t(event) - 1,
                                  data, nullptr, IBinder::FLAG_ONEWAY);
    if (status != OK) diagnostic("card event %d failed: %d\n", id, status);
}

void reportCard(int32_t id, const CardStatus& state) {
    std::lock_guard guard(session.lock);
    auto card = session.cards.find(id);
    if (card != session.cards.end()) card->second.status = state;
}

void cardEvent(int32_t id, CardEvent event, extent size, bool turned) {
    sp<IBinder> owner;
    {
        std::lock_guard guard(session.lock);
        auto card = session.cards.find(id);
        if (card == session.cards.end()) return;
        owner = card->second.owner;
    }
    if (event == CardEvent::Resize)
        __android_log_print(ANDROID_LOG_INFO, "Wayflinger", "card %d resized to %dx%d", id,
                            size.width, size.height);
    sendCardEvent(owner, id, event, size, turned);
}

bool submitted(unsigned frame) {
    if (initService && !windowMode && frame == 1)
        __system_property_set("waydroid.open_windows", "1");
    {
        std::lock_guard guard(session.lock);
        if (frame) session.submitted++;
        else session.deferred++;
        if (session.phase != Session::Latched) return true;
        stageBatch();
        session.phase = Session::Idle;
    }
    finish();
    session.changed.notify_one();
    return true;
}

void shutdownServer() {
    {
        std::lock_guard guard(session.lock);
        session.closing = true;
        session.retiring = true;
        session.changed.notify_one();
    }
    if (session.worker.joinable()) session.worker.join();
    for (const auto& item : session.batch) complete(item.callbacks, -1);
    for (auto& state : session.pending) prepare({}, std::move(state.state), DEAD_OBJECT);
}

// Full UI close hides the display. WayDroidService sets active_apps on launch.
bool awaitLaunch() {
    constexpr auto active = "waydroid.active_apps";
    diagnostic("display closed, waiting for a launch\n");
    if (__system_property_set(active, "none") != 0) return false;
    __system_property_set("waydroid.open_windows", "0");
    const auto* prop = __system_property_find(active);
    if (!prop) return false;
    struct State {
        uint32_t serial;
        bool hidden;
    } state{};
    for (;;) {
        __system_property_read_callback(
                prop,
                [](void* data, const char*, const char* value, uint32_t serial) {
                    *static_cast<State*>(data) = {serial, !strcmp(value, "none")};
                },
                &state);
        if (!state.hidden) break;
        uint32_t next;
        __system_property_wait(prop, state.serial, &next, nullptr);
    }
    std::lock_guard guard(session.lock);
    session.redraw = true;
    return true;
}

Status Composer::createVirtualDisplay(const std::string& name, bool secure, OptimizationPolicy,
                                      const std::string&, float, sp<IBinder>* out) {
    if (!privilegedClient()) return Status::fromStatusT(PERMISSION_DENIED);
    std::lock_guard guard(session.lock);
    if (session.outputs.size() >= 32) return Status::fromStatusT(NO_MEMORY);
    auto token = sp<BBinder>::make();
    session.outputs.emplace(token, std::make_shared<Output>(name, secure, [] {
        std::lock_guard guard(session.lock);
        return session.nodes;
    }));
    *out = token;
    return Status::ok();
}

Status Composer::destroyVirtualDisplay(const sp<IBinder>& token) {
    if (!privilegedClient()) return Status::fromStatusT(PERMISSION_DENIED);
    std::shared_ptr<Output> output; // joins its thread outside the lock
    {
        std::lock_guard guard(session.lock);
        auto it = session.outputs.find(token);
        if (it == session.outputs.end()) return Status::fromStatusT(NAME_NOT_FOUND);
        output = std::move(it->second);
        session.outputs.erase(it);
    }
    return Status::ok();
}

Status Composer::addRegionSamplingListener(const gui::ARect& area, const sp<IBinder>& stop,
                                           const sp<gui::IRegionSamplingListener>& listener) {
    if (!readsScreen()) return Status::fromStatusT(PERMISSION_DENIED);
    int32_t id = 0;
    if (stop) {
        std::lock_guard guard(session.lock);
        if (auto node = findNode(session.nodes, stop)) id = node->state.id;
    }
    const Rect rect(area.left, area.top, area.right, area.bottom);
    return Status::fromStatusT(sampler.add(rect, id, listener) ? OK : BAD_VALUE);
}

Status Composer::addRegionSamplingListenerWithStopLayerId(
        const gui::ARect& area, int32_t stop, const sp<gui::IRegionSamplingListener>& listener) {
    if (!privilegedClient()) return Status::fromStatusT(PERMISSION_DENIED);
    const Rect rect(area.left, area.top, area.right, area.bottom);
    return Status::fromStatusT(sampler.add(rect, stop, listener) ? OK : BAD_VALUE);
}

Status Composer::removeRegionSamplingListener(const sp<gui::IRegionSamplingListener>& listener) {
    if (!readsScreen()) return Status::fromStatusT(PERMISSION_DENIED);
    if (!listener) return Status::fromStatusT(BAD_VALUE);
    sampler.remove(listener);
    return Status::ok();
}

Status Composer::getRegionSamplingListeners(std::vector<gui::RegionSamplingDescriptor>* out) {
    if (!privilegedClient()) return Status::fromStatusT(PERMISSION_DENIED);
    *out = sampler.list();
    return Status::ok();
}

Status Composer::setGlobalShadowSettings(const gui::Color& ambient, const gui::Color& spot,
                                         float lightY, float lightZ, float lightRadius) {
    if (!privilegedClient()) return Status::fromExceptionCode(Status::EX_SECURITY);
    std::lock_guard guard(session.lock);
    auto& shadow = globalShadow();
    shadow.ambientColor = {ambient.r, ambient.g, ambient.b, ambient.a};
    shadow.spotColor = {spot.r, spot.g, spot.b, spot.a};
    shadow.lightPos = {0, lightY, lightZ};
    shadow.lightRadius = lightRadius;
    return Status::ok();
}

Status Composer::captureLayersSync(const gui::LayerCaptureArgs& args,
                                   gui::ScreenCaptureResults* out) {
    if (!mayCapture(args.captureArgs)) {
        out->fenceResult = base::unexpected(PERMISSION_DENIED);
        return Status::ok();
    }
    std::promise<gui::ScreenCaptureResults> done;
    auto result = done.get_future();
    captureThread.post([&] {
        done.set_value(captureLayer(args.layerHandle, args.childrenOnly, args.captureArgs, {}));
    });
    *out = result.get();
    return Status::ok();
}

// Async requests are oneway. A Binder error alone leaves the caller waiting.
Status captureError(const sp<gui::IScreenCaptureListener>& listener, status_t error) {
    gui::ScreenCaptureResults result;
    result.fenceResult = base::unexpected(error);
    listener->onScreenCaptureCompleted(result);
    return Status::ok();
}

Status Composer::captureLayers(const gui::LayerCaptureArgs& args,
                               const sp<gui::IScreenCaptureListener>& listener) {
    if (!listener) return Status::fromExceptionCode(Status::EX_ILLEGAL_ARGUMENT);
    if (!mayCapture(args.captureArgs)) return captureError(listener, PERMISSION_DENIED);
    captureThread.post([args, listener] {
        listener->onScreenCaptureCompleted(
                captureLayer(args.layerHandle, args.childrenOnly, args.captureArgs, {}));
    });
    return Status::ok();
}

Status Composer::captureDisplayById(int64_t id, const gui::CaptureArgs& args,
                                    const sp<gui::IScreenCaptureListener>& listener) {
    if (!listener) return Status::fromExceptionCode(Status::EX_ILLEGAL_ARGUMENT);
    auto uid = IPCThreadState::self()->getCallingUid();
    if (uid != AID_ROOT && uid != AID_SYSTEM && uid != AID_GRAPHICS && uid != AID_SHELL)
        return captureError(listener, PERMISSION_DENIED);
    gui::DisplayCaptureArgs display;
    if (!getPhysicalDisplayToken(id, &display.displayToken).isOk())
        return captureError(listener, NAME_NOT_FOUND);
    display.captureArgs = args;
    return captureDisplay(display, listener);
}

Status Composer::captureDisplay(const gui::DisplayCaptureArgs& args,
                                const sp<gui::IScreenCaptureListener>& listener) {
    if (!listener) return Status::fromExceptionCode(Status::EX_ILLEGAL_ARGUMENT);
    if (!mayCapture(args.captureArgs)) return captureError(listener, PERMISSION_DENIED);
    if (!ownsDisplay(args.displayToken)) return captureError(listener, NAME_NOT_FOUND);
    sp<IBinder> root;
    {
        std::lock_guard guard(session.lock);
        root = session.root;
    }
    captureThread.post([args, listener, root] {
        listener->onScreenCaptureCompleted(
                captureLayer(root, false, args.captureArgs, {args.width, args.height}));
    });
    return Status::ok();
}

// As with the stock composer, a boot in the background shows no window.
void awaitFirstLaunch() {
    session.requested = false;
    std::thread([] {
        uint32_t serial = 0;
        for (;;) {
            char active[PROP_VALUE_MAX] = {};
            __system_property_get("waydroid.active_apps", active);
            if (*active && strcmp(active, "none")) break;
            __system_property_wait(nullptr, serial, &serial, nullptr);
        }
        std::lock_guard guard(session.lock);
        session.requested = true;
        session.redraw = true;
        eventfd_write(session.wake, 1);
    }).detach();
}

int serve(bool system) {
    session.system = system;
    session.compositor = sp<Composer>::make();
    session.wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    auto sm = defaultServiceManager();
    const String16 legacy(system ? "SurfaceFlinger" : kLegacy);
    const String16 aidl(system ? "SurfaceFlingerAIDL" : kAidl);
    if (sm->checkService(legacy) || sm->checkService(aidl)) {
        __android_log_print(ANDROID_LOG_ERROR, "Wayflinger", "another compositor is registered");
        return 1;
    }
    if (session.wake < 0 ||
        (!system && sm->addService(String16(kTasks), sp<TaskController>::make()) != OK) ||
        sm->addService(legacy, sp<Legacy>::make()) != OK ||
        sm->addService(aidl, session.compositor) != OK) {
        __android_log_print(ANDROID_LOG_ERROR, "Wayflinger", "cannot register services");
        return 1;
    }
    if (initService && windowMode) {
        clipboard::start(session.wake);
        awaitFirstLaunch();
    }
    session.worker = std::thread(workerLoop);
    puts("platform services ready");
    int status;
    do {
        if (windowMode) {
            {
                std::lock_guard guard(session.lock);
                session.redraw = true;
            }
            status = presentDirect({session.wake, collectPlanes, dispatch, submitted, cardEvent,
                                     true, fitDisplay, reportCard, hostRefresh});
        } else {
            status = present({session.wake, update, dispatch, submitted, nullptr,
                              initService ? renderDisplay : nullptr, displaySize},
                             kTaskId);
        }
    } while (initService && status == 0 && awaitLaunch());
    if (status) __android_log_print(ANDROID_LOG_ERROR, "Wayflinger", "presenter failed: %d", status);
    shutdownServer();
    return status;
}

}  // namespace

Attachment::~Attachment() {
    if (listener) listener->onReleaseBuffer(id, Fence::NO_FENCE, waydroid::maxAcquired, false);
    if (channel) {
        auto result = channel->writeReleaseFence(id, Fence::NO_FENCE, waydroid::maxAcquired);
        if (result != OK && result != -EPIPE && result != -ECONNRESET)
            diagnostic("buffer release channel error %d\n", result);
    }
    frame.reset();
    if (superseded) eventfd_write(session.wake, 1);
}

std::string property(const char* name) {
    char value[PROP_VALUE_MAX] = {};
    __system_property_get(name, value);
    return value;
}

// Size and density: SF_DISPLAY for tests, then the user's settings, then the host.
bool configureDisplay(const HostOutput& output) {
    int width = 1280, height = 720, dpi = 160;
    auto usable = [](int size) { return size >= 320 && size <= 4096; };
    if (const char* profile = getenv("SF_DISPLAY")) {
        char extra;
        if (sscanf(profile, "%4dx%4d@%3d%c", &width, &height, &dpi, &extra) != 3 ||
            !usable(width) || !usable(height) || dpi < 120 || dpi > 640)
            return false;
    } else if (getenv("SF_PACKAGED")) {
        if (usable(output.size.width) && usable(output.size.height)) {
            width = output.size.width;
            height = output.size.height;
        }
        if (int size = atoi(property("persist.waydroid.width").c_str()); usable(size)) width = size;
        if (int size = atoi(property("persist.waydroid.height").c_str()); usable(size)) height = size;
        dpi = atoi(property("ro.sf.lcd_density").c_str());
        if (dpi < 72 || dpi > 1000) {
            dpi = 180 * output.scale;
            __system_property_set("ro.sf.lcd_density", std::to_string(dpi).c_str());
        }
        __system_property_set("waydroid.display_scale", std::to_string(output.scale).c_str());
    }
    waydroid::displayWidth = width;
    waydroid::displayHeight = height;
    waydroid::displayDpi = dpi;
    displaySize = {width, height};
    setDisplaySizeProps();
    return true;
}

int main(int argc, char** argv) {
    setbuf(stdout, nullptr);
    const bool desktopHint = argc == 4 && !strncmp(argv[3], "--desktop_file_hint=", 20);
    if (desktopHint) argc = 3;
#ifndef SF_NO_TESTS
    if (argc == 2 && !strcmp(argv[1], "cards-test")) return testCards();
    if (argc == 2 && !strcmp(argv[1], "capture-test")) return testCapture();
    if (argc == 2 && !strcmp(argv[1], "gles-test")) return testGles();
    if (argc == 3 && !strcmp(argv[1], "isolated")) return launchTestNamespace(argv[2]);
#endif
    initService = argc == 3 && !strcmp(argv[1], "init") && getppid() == 1 && getuid() == 1000;
    bool system = initService || (argc == 3 && !strcmp(argv[1], "system"));
    if (system) {
        struct stat driver{}, test{};
        if (stat("/dev/binder", &driver) || stat(argv[2], &test) || !S_ISCHR(driver.st_mode) ||
            driver.st_rdev != test.st_rdev)
            return 2;
    }
    if (argc == 2 && (!strcmp(argv[1], "client") || !strcmp(argv[1], "abandon"))) {
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGUSR1);
        pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    }
    if (initService) {
        signal(SIGPIPE, SIG_IGN);
        // The Waydroid session passes its socket in these properties.
        if (auto dir = property("waydroid.xdg_runtime_dir"); !dir.empty())
            setenv("XDG_RUNTIME_DIR", dir.c_str(), false);
        if (auto socket = property("waydroid.wayland_display"); !socket.empty())
            setenv("WAYLAND_DISPLAY", socket.c_str(), false);
        HostOutput output;
        // Decided before any layer exists: nodes hold either copies or buffers.
        auto backend = choosePresentation(desktopHint, &output);
        windowMode = backend != Presentation::Copy;
        presentation = backend == Presentation::Direct ? "direct" : windowMode ? "shm" : "copy";
        __android_log_print(ANDROID_LOG_INFO, "Wayflinger", "presentation %s", presentation);
        if (output.period) waydroid::vsync.period = output.period;
        if (!configureDisplay(output)) return 2;
    }
    ProcessState::self()->startThreadPool();
#ifndef SF_NO_TESTS
    if (argc == 2 && !strcmp(argv[1], "producer")) return testProducer();
    if (argc == 2 && !strcmp(argv[1], "display")) return testDisplay();
#endif
    if (argc == 1 || system) return serve(system);
#ifndef SF_NO_TESTS
    if (argc == 2 && (!strcmp(argv[1], "client") || !strcmp(argv[1], "abandon")))
        return testClient(!strcmp(argv[1], "abandon"));
#endif
    return 2;
}
