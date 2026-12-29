// Presents a card as synchronized Wayland subsurfaces or one composed buffer.
#include "direct.h"
#include "card-input.h"
#include "clipboard.h"
#include "compose.h"
#include "mir-shell.h"
#include <sys/eventfd.h>
#include <atomic>
#include <sys/socket.h>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <android/log.h>
#include <utils/SystemClock.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <map>
#include <set>
#include <hardware/gralloc.h>
#include <wayland-client.h>
#include <fractional-scale-v1-client-protocol.h>
#include <viewporter-client-protocol.h>
#include <presentation-time-client-protocol.h>
#include <wayland-android-client-protocol.h>
#include <linux-dmabuf-unstable-v1-client-protocol.h>
#include <drm_fourcc.h>
#include <android/gralloc_handle.h>
#include <cros_gralloc_handle.h>
#include <xdg-activation-v1-client-protocol.h>
#include "xdg-shell-client-protocol.h"
extern "C" {
#include "seat.h"
}

using android::GraphicBuffer;
using android::sp;
using android::wp;

namespace {
std::atomic<int32_t> droppedCard = -1;
std::atomic<int32_t> stalledCard = -1;
bool lomiri = false;
// How gralloc handles reach the host, chosen once from ro.hardware.gralloc as
// the HWC does: android_wlegl, or dma-buf from libdrm (gbm) or minigbm handles.
enum class Gralloc { None, Wlegl, Gbm, Cros } gralloc = Gralloc::None;

void info(const char* format, ...) {
    va_list args;
    va_start(args, format);
    __android_log_vprint(ANDROID_LOG_INFO, "Wayflinger", format, args);
    va_end(args);
}

// A wl_buffer for one GraphicBuffer. held keeps the latched buffer from its
// producer until the host releases the wl_buffer.
struct Import {
    wl_buffer* buffer = nullptr;
    wp<GraphicBuffer> source;
    std::shared_ptr<Attachment> held;
};

struct Child {
    wl_surface* surface = nullptr;
    wl_subsurface* subsurface = nullptr;
    wp_viewport* viewport = nullptr;
    std::weak_ptr<Attachment> shown;
    bool opaque = false, parked = false;
    int x = INT32_MIN, y = INT32_MIN, width = 0, height = 0;
    wl_fixed_t source[4] = {-1, -1, -1, -1};
};

struct Slot {
    wl_buffer* buffer = nullptr;
    std::shared_ptr<uint32_t> pixels;
    std::shared_ptr<Attachment> gpu;
    extent size{};
    bool busy = false;

    // Imports hold the render target until wl_buffer.release.
    bool available() const { return !busy && gpu.use_count() <= 1; }

    void clear() {
        if (buffer) wl_buffer_destroy(buffer);
        buffer = nullptr;
        pixels.reset();
        gpu.reset();
    }
    ~Slot() { clear(); }

    bool allocate(wl_shm* shm, extent requested, bool useGpu,
                  const std::shared_ptr<std::atomic_size_t>& allocated) {
        if ((useGpu ? bool(gpu) : bool(buffer)) && size.width == requested.width &&
            size.height == requested.height) return true;
        clear();
        size = requested;
        const size_t bytes = size_t(size.width) * size.height * 4;
        if (*allocated + bytes > 192 * 1024 * 1024) return false;
        if (useGpu) {
            *allocated += bytes;
            gpu = {new Attachment, [allocated, bytes](Attachment* target) {
                delete target;
                *allocated -= bytes;
            }};
            return true;
        }
        int fd = memfd_create("sf-card", MFD_CLOEXEC);
        if (fd < 0) return false;
        if (!ftruncate(fd, bytes)) {
            auto addr = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (addr != MAP_FAILED) {
                *allocated += bytes;
                pixels = {static_cast<uint32_t*>(addr), [allocated, bytes](uint32_t* p) {
                    munmap(p, bytes);
                    *allocated -= bytes;
                }};
                auto pool = wl_shm_create_pool(shm, fd, bytes);
                buffer = wl_shm_pool_create_buffer(pool, 0, size.width, size.height,
                                                   size.width * 4, WL_SHM_FORMAT_XRGB8888);
                wl_shm_pool_destroy(pool);
                static const wl_buffer_listener listener = {
                    [](void* data, wl_buffer*) { static_cast<Slot*>(data)->busy = false; }};
                wl_buffer_add_listener(buffer, &listener, this);
            }
        }
        close(fd);
        return buffer != nullptr;
    }
};

struct Job {
    std::vector<Plane> planes;
    extent size;
    android::mat4 colorMatrix;
    sp<android::IBinder> application;
    std::shared_ptr<uint32_t> pixels;
    std::shared_ptr<Attachment> gpu;
    Slot* slot;
    bool ok = false;
    std::atomic<bool> ready = false;
};

// Only the presentation thread touches Wayland objects. A closed window drops
// its queued job, and an in-flight readback keeps its own mappings alive.
class Renderer {
    std::mutex lock;
    std::condition_variable changed;
    std::deque<std::weak_ptr<Job>> queued;
    bool quit = false;
    std::thread worker;

    void run() {
        for (;;) {
            std::unique_lock guard(lock);
            changed.wait(guard, [&] { return quit || !queued.empty(); });
            if (quit) return;
            auto job = queued.front().lock();
            queued.pop_front();
            guard.unlock();
            if (!job) continue;
            job->ok = job->gpu ? composeGles(job->planes, job->size, job->gpu->buffer, job->colorMatrix)
                               : compose(job->planes, job->size, job->pixels.get(), job->colorMatrix);
            job->planes.clear();
            job->ready = true;
            eventfd_write(fd, 1);
        }
    }

  public:
    int fd = -1;
    std::shared_ptr<std::atomic_size_t> allocated = std::make_shared<std::atomic_size_t>(0);

    bool submit(const std::shared_ptr<Job>& job) {
        if (!worker.joinable()) {
            fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
            if (fd < 0) return false;
            worker = std::thread([this] { run(); });
        }
        std::lock_guard guard(lock);
        queued.push_back(job);
        changed.notify_one();
        return true;
    }

    ~Renderer() {
        if (!worker.joinable()) return;
        {
            std::lock_guard guard(lock);
            quit = true;
            changed.notify_one();
        }
        worker.join();
        close(fd);
    }
};

// One Wayland connection. Every card gets its own, as with the HWC's task
// connections, because Lomiri binds a connection to the app of its first surface.
struct Host {
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_callback* discovery = nullptr;
    Renderer* renderer = nullptr;
    wl_compositor* compositor = nullptr;
    wl_subcompositor* subcompositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* shell = nullptr;
    xdg_activation_v1* activation = nullptr;
    wp_viewporter* viewporter = nullptr;
    wp_fractional_scale_manager_v1* scales = nullptr;
    android_wlegl* wlegl = nullptr;
    zwp_linux_dmabuf_v1* dmabuf = nullptr;
    std::map<uint32_t, std::vector<uint64_t>> modifiers; // DRM format -> host modifiers
    wl_buffer* fill = nullptr;
    std::map<uint32_t, wl_buffer*> colors; // premultiplied ARGB -> 1x1 buffer
    std::multimap<uint64_t, Import> imports;
    struct seat seat {};
    clipboard::Device clipboard;
    bool probe = false;
    struct Monitor {
        wl_output* handle = nullptr;
        int64_t period = 0;
        extent size{};
        int scale = 1;
    };
    std::map<uint32_t, Monitor> monitors;
    wp_presentation* timing = nullptr;
    mir_shell_v1* mir = nullptr;
    bool monotonic = false;
};

struct Shared {
    struct RetiringHost {
        std::unique_ptr<Host> host;
        int64_t deadline;
    };
    Renderer renderer;
    std::vector<RetiringHost> retiring;
    std::set<std::string> openApps;
    int openWindows = -1;
    int64_t fitAt = 0;
    bool turn = false; // the next fit follows a turn of the screen
};

struct Window {
    std::unique_ptr<Host> conn;
    Host* tokenHost = nullptr;
    wl_surface* root = nullptr;
    xdg_surface* xdg = nullptr;
    xdg_toplevel* top = nullptr;
    mir_regular_surface_v1* mir = nullptr;
    uint32_t orientations = 0;
    xdg_activation_v1* activation = nullptr;
    xdg_activation_token_v1* token = nullptr;
    std::string package;
    wp_viewport* rootViewport = nullptr;
    wp_fractional_scale_v1* fractional = nullptr;
    // On the root and the topmost child, see commitRoot. The first one counts.
    wl_callback* callbacks[2] = {};
    // Hosts before xdg-shell v6 may only show that a window is hidden by withholding these.
    bool withheld = false;
    // Mir answers a commit within a frame, but takes over 100 ms while the screen is off.
    wl_callback* probe = nullptr;
    int64_t probedAt = 0, slowSince = 0;
    int fast = 0;
    bool dark = false;
    bool unseen() const { return suspended || withheld || dark; }
    uint32_t scale = 120;
    extent logical{640, 480}, proposed{}, display{};
    extent requested{};
    bool activated = false, proposedActive = false, activationPending = false;
    bool sized = false; // the host or a sibling gave a size, not the placeholder
    int64_t configuredAt = 0, connectBy = 0, retryAt = 0, stalledUntil = 0;
    unsigned losses = 0;
    bool published = false;
    bool suspended = false, proposedSuspended = false, hidden = false;
    bool configured = false, closing = false, layout = true, raisePending = false;
    wl_output* monitor = nullptr; // the last one entered
    std::vector<struct wp_presentation_feedback*> feedback;
    int64_t committedAt = 0, activatedAt = 0, seen = 0;
    int64_t unseenAt = 0;
    int64_t shownAt = 0; // uncovered, but not active since
    // A lone opaque layer goes on the root itself: every subsurface costs the host a layer.
    bool onRoot = false, rootFresh = false;
    std::weak_ptr<Attachment> rootShown;
    std::map<uint64_t, Child> children;
    std::vector<uint64_t> order;
    std::vector<Plane> planes;
    android::mat4 colorMatrix;
    sp<android::IBinder> application;
    Slot slots[2];
    std::shared_ptr<Job> job;
    bool gpuFailed = false;
    CardStatus status;
    CardInput input;
    unsigned frame = 0;
    const char* fallback = nullptr; // why the last frame was composed
};

void released(void* data, wl_buffer*) {
    static_cast<Import*>(data)->held.reset();
}
const wl_buffer_listener releaseListener = {released};

wl_buffer* createPixel(Host& p, uint32_t argb, uint32_t format) {
    int fd = memfd_create("sf-pixel", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, 4) || pwrite(fd, &argb, 4, 0) != 4) {
        if (fd >= 0) close(fd);
        return nullptr;
    }
    auto pool = wl_shm_create_pool(p.shm, fd, 4);
    close(fd);
    auto buffer = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, format);
    wl_shm_pool_destroy(pool);
    return buffer;
}

wl_buffer* createFill(Host& p) {
    return createPixel(p, 0, WL_SHM_FORMAT_XRGB8888);
}

// A solid layer is one pixel stretched by its viewport. Its content never
// changes, so one buffer serves every surface with that colour.
wl_buffer* colorBuffer(Host& host, uint32_t rgb, float opacity) {
    unsigned a = std::lround(std::clamp(opacity, 0.f, 1.f) * 255);
    auto scale = [&](int shift) { return (((rgb >> shift) & 255) * a + 127) / 255 << shift; };
    uint32_t argb = a << 24 | scale(16) | scale(8) | scale(0);
    if (auto it = host.colors.find(argb); it != host.colors.end()) return it->second;
    // A fading dim walks through alpha values; past the cap such frames compose.
    if (host.colors.size() >= 512) return nullptr;
    return host.colors[argb] = createPixel(host, argb, WL_SHM_FORMAT_ARGB8888);
}

uint32_t drmFormat(const Host& host, int hal) {
    auto offered = [&](uint32_t f) { return host.modifiers.count(f) ? f : 0; };
    switch (hal) {
        case HAL_PIXEL_FORMAT_RGBA_8888: return offered(DRM_FORMAT_ABGR8888);
        case HAL_PIXEL_FORMAT_RGBX_8888: return offered(DRM_FORMAT_XBGR8888);
        case HAL_PIXEL_FORMAT_BGRA_8888: return offered(DRM_FORMAT_ARGB8888);
        case HAL_PIXEL_FORMAT_RGB_565: return offered(DRM_FORMAT_RGB565);
        default: return 0;
    }
}

bool isRgb(int hal) {
    switch (hal) {
        case HAL_PIXEL_FORMAT_RGBA_8888:
        case HAL_PIXEL_FORMAT_RGBX_8888:
        case HAL_PIXEL_FORMAT_RGB_888:
        case HAL_PIXEL_FORMAT_RGB_565:
        case HAL_PIXEL_FORMAT_BGRA_8888:
        case HAL_PIXEL_FORMAT_RGBA_FP16:
        case HAL_PIXEL_FORMAT_RGBA_1010102:
            return true;
        default:
            return false;
    }
}

// One-plane dma-buf import, as the HWC's create_buffer_gbm/cros. Multi-plane
// formats (YUV video) are left to the composed path.
wl_buffer* dmabufBuffer(Host& host, const GraphicBuffer& buffer) {
    if (!host.dmabuf) return nullptr;
    int fd;
    uint32_t format, stride, offset = 0;
    uint64_t modifier;
    if (gralloc == Gralloc::Cros) {
        auto h = reinterpret_cast<const cros_gralloc_handle*>(buffer.handle);
        if (h->num_planes != 1 || !host.modifiers.count(h->format)) return nullptr;
        fd = h->fds[0];
        format = h->format;
        stride = h->strides[0];
        offset = h->offsets[0];
        modifier = h->format_modifier;
    } else {
        auto h = reinterpret_cast<const gralloc_handle_t*>(buffer.handle);
        format = drmFormat(host, h->format);
        if (!format) return nullptr;
        fd = h->prime_fd;
        stride = h->stride;
        modifier = h->modifier;
    }
    // A host that lists a format only with the implicit modifier rejects an
    // explicit LINEAR with a fatal protocol error.
    const auto& offered = host.modifiers[format];
    if (modifier == DRM_FORMAT_MOD_LINEAR &&
        std::find(offered.begin(), offered.end(), modifier) == offered.end())
        modifier = DRM_FORMAT_MOD_INVALID;
    auto params = zwp_linux_dmabuf_v1_create_params(host.dmabuf);
    zwp_linux_buffer_params_v1_add(params, fd, 0, offset, stride, modifier >> 32,
                                   modifier & 0xffffffff);
    auto imported = zwp_linux_buffer_params_v1_create_immed(params, buffer.getWidth(),
                                                            buffer.getHeight(), format, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    return imported;
}

// Hands the gralloc handle to the host, as the HWC does for GRALLOC_ANDROID.
Import* importBuffer(Host& host, const sp<GraphicBuffer>& buffer) {
    auto range = host.imports.equal_range(buffer->getId());
    for (auto it = range.first; it != range.second; ++it) {
        if (!it->second.held && it->second.source.promote() == buffer) return &it->second;
    }
    const native_handle_t* handle = buffer->handle;
    if (!handle) return nullptr;
    for (int i = 0; i < handle->numFds; i++)
        if (fcntl(handle->data[i], F_GETFD) == -1) return nullptr;
    if (gralloc != Gralloc::Wlegl) {
        auto imported = dmabufBuffer(host, *buffer);
        if (!imported) return nullptr;
        auto& entry = host.imports.emplace(buffer->getId(), Import{imported, buffer, {}})->second;
        wl_buffer_add_listener(entry.buffer, &releaseListener, &entry);
        return &entry;
    }
    wl_array ints;
    wl_array_init(&ints);
    auto data = static_cast<int*>(wl_array_add(&ints, handle->numInts * sizeof(int)));
    memcpy(data, handle->data + handle->numFds, handle->numInts * sizeof(int));
    auto wlegl = android_wlegl_create_handle(host.wlegl, handle->numFds, &ints);
    wl_array_release(&ints);
    for (int i = 0; i < handle->numFds; i++) android_wlegl_handle_add_fd(wlegl, handle->data[i]);
    auto imported = android_wlegl_create_buffer(host.wlegl, buffer->getWidth(), buffer->getHeight(),
                                               buffer->getStride(), buffer->getPixelFormat(),
                                               GRALLOC_USAGE_HW_RENDER, wlegl);
    android_wlegl_handle_destroy(wlegl);
    if (!imported) return nullptr;
    auto& entry = host.imports.emplace(buffer->getId(), Import{imported, buffer, {}})->second;
    wl_buffer_add_listener(entry.buffer, &releaseListener, &entry);
    return &entry;
}

void collectImports(Host& p) {
    for (auto it = p.imports.begin(); it != p.imports.end();) {
        if (!it->second.held && !it->second.source.promote()) {
            wl_buffer_destroy(it->second.buffer);
            it = p.imports.erase(it);
        } else {
            ++it;
        }
    }
}

Child& child(Host& host, Window& p, uint64_t id) {
    auto& c = p.children[id];
    if (c.surface) return c;
    c.surface = wl_compositor_create_surface(host.compositor);
    c.subsurface = wl_subcompositor_get_subsurface(host.subcompositor, c.surface, p.root);
    c.viewport = wp_viewporter_get_viewport(host.viewporter, c.surface);
    // Input goes to the root surface, where the seat maps it to the display.
    auto region = wl_compositor_create_region(host.compositor);
    wl_surface_set_input_region(c.surface, region);
    wl_region_destroy(region);
    return c;
}

void destroyChild(Child& c) {
    wp_viewport_destroy(c.viewport);
    wl_subsurface_destroy(c.subsurface);
    wl_surface_destroy(c.surface);
}

extent pixelSize(const Window& p) {
    extent pixels = p.logical;
    scene_buffer_size(p.logical, p.scale, &pixels);
    return pixels;
}

struct Draw {
    uint64_t id;
    android::FloatRect bounds;
    android::FloatRect source;
    wl_buffer* buffer = nullptr;
    std::shared_ptr<Attachment> attachment;
    Import* imported = nullptr;
    bool opaque = false;
};

// Leaves only what an opaque layer over the whole window does not hide.
void dropCovered(const Window& p, std::vector<Draw>& draws) {
    auto covers = [&](const Draw& draw) {
        const auto& b = draw.bounds;
        return draw.opaque && b.left <= 0 && b.top <= 0 && b.right >= p.display.width &&
                b.bottom >= p.display.height;
    };
    auto top = std::find_if(draws.rbegin(), draws.rend(), covers);
    if (top != draws.rend()) draws.erase(draws.begin(), top.base() - 1);
}

bool fitsRoot(const Window& p, const std::vector<Draw>& draws) {
    if (p.dark || draws.size() != 1 || !draws[0].opaque || !draws[0].attachment) return false;
    const auto& draw = draws[0];
    const auto& buffer = draw.attachment->buffer;
    const auto pixels = pixelSize(p);
    // Same shape, so no letterbox, and the whole buffer: the root viewport has no source.
    return std::abs(int64_t(pixels.width) * p.display.height -
                    int64_t(pixels.height) * p.display.width) <= std::max(pixels.width, pixels.height) &&
            draw.bounds == android::FloatRect(0, 0, p.display.width, p.display.height) &&
            draw.source.getWidth() >= buffer->getWidth() - 1 &&
            draw.source.getHeight() >= buffer->getHeight() - 1;
}

// Reserve all needed imports before changing any synchronized child. Returns
// why the window must be composed instead, or nullptr.
const char* stageDirect(Host& host, Window& window, std::vector<Draw>& draws) {
    for (const auto& plane : window.planes) {
        if (plane.effect) return "shadow, blur or border";
        if (!plane.clips.empty()) return "clip or rounded corners";
        if (plane.warped()) return "stretched content";
        if (plane.tinted()) return "layer colour transform";
        if (plane.conversion()) return "wide or HDR colours";
        if (!plane.attachment && !plane.pixels) {
            auto buffer = colorBuffer(host, plane.color, plane.opacity);
            if (!buffer) return "colour buffer";
            draws.push_back({plane.id, plane.bounds, {0, 0, 1, 1}, buffer, {}, nullptr,
                             plane.opacity >= 1});
            continue;
        }
        const auto& t = plane.sample;
        if (!plane.attachment || (!host.wlegl && !host.dmabuf)) return "CPU pixels";
        if (plane.opacity < 1) return "layer opacity";
        if (t.dtdx() != 0 || t.dtdy() != 0 || t.dsdx() <= 0 || t.dsdy() <= 0)
            return "rotation or flip";
        const auto& buffer = plane.attachment->buffer;
        // The host samples a gralloc handle as RGB, so decoder output stays black.
        if (gralloc == Gralloc::Wlegl && !isRgb(buffer->getPixelFormat())) return "video format";
        auto source = t.transform(plane.bounds).intersect(
                {0, 0, float(buffer->getWidth()), float(buffer->getHeight())});
        if (source.getWidth() < 1 || source.getHeight() < 1) return "empty source";
        // qtmir ignores a viewport's source and squeezes in the whole buffer.
        if (lomiri && (source.getWidth() < buffer->getWidth() - 1 ||
                       source.getHeight() < buffer->getHeight() - 1)) return "cropped buffer";
        draws.push_back({plane.id, plane.bounds, source, nullptr, plane.attachment, nullptr,
                         plane.opaque});
    }
    dropCovered(window, draws);
    const bool onRoot = fitsRoot(window, draws);
    for (auto& draw : draws) {
        if (!draw.attachment) continue;
        if (onRoot) {
            if (window.onRoot && window.rootShown.lock() == draw.attachment) continue;
        } else {
            auto child = window.children.find(draw.id);
            if (child != window.children.end() && child->second.shown.lock() == draw.attachment) continue;
        }
        auto import = importBuffer(host, draw.attachment->buffer);
        if (!import) {
            for (auto& d : draws)
                if (d.imported) d.imported->held.reset();
            return "buffer import";
        }
        import->held = draw.attachment;
        draw.imported = import;
        draw.buffer = import->buffer;
    }
    return nullptr;
}

bool stage(Host& host, Window& window, std::vector<Draw>& draws) {
    if (window.job) {
        if (!window.job->ready) return false;
        auto job = std::move(window.job);
        if (job->application == window.application && job->size.width == window.display.width &&
            job->size.height == window.display.height && job->colorMatrix == window.colorMatrix) {
            android::FloatRect bounds{0, 0, float(job->size.width), float(job->size.height)};
            if (job->gpu) {
                auto imported = job->ok ? importBuffer(host, job->gpu->buffer) : nullptr;
                if (imported) {
                    imported->held = job->gpu;
                    draws.push_back({0, bounds, bounds, imported->buffer, job->gpu, imported, true});
                    window.status.gles++;
                    return true;
                }
                info("GLES %s failed for %s, trying SHM", job->ok ? "import" : "composition",
                     window.package.c_str());
                window.gpuFailed = true;
                window.layout = true;
            } else if (job->ok) {
                draws.push_back({0, bounds, bounds, job->slot->buffer, {}, nullptr, true});
                job->slot->busy = true;
                window.status.shm++;
                return true;
            } else {
                info("composing %s failed", window.package.c_str());
            }
        }
    }
    if (!window.layout) return false;
    const char* reason = window.colorMatrix == android::mat4{}
            ? stageDirect(host, window, draws) : "display color transform";
    if (reason != window.fallback && (!reason || !window.fallback || strcmp(reason, window.fallback)))
        info("%s %s%s", window.package.empty() ? "full UI" : window.package.c_str(),
             reason ? "composed: " : "direct", reason ? reason : "");
    window.fallback = reason;
    if (!reason) {
        window.layout = false;
        for (auto& slot : window.slots)
            if (slot.available()) slot.clear();
        return true;
    }
    draws.clear();
    bool gpu = !window.gpuFailed && (host.wlegl || host.dmabuf) &&
            std::all_of(window.planes.begin(), window.planes.end(), [](const Plane& plane) {
                return !plane.pixels && plane.clips.size() <= 4;
            });
    for (auto& slot : window.slots) {
        if (!slot.available()) continue;
        window.layout = false;
        if (!slot.allocate(host.shm, window.display, gpu, host.renderer->allocated)) {
            info("no render slot for %dx%d", window.display.width, window.display.height);
            return false;
        }
        auto job = std::make_shared<Job>();
        job->planes = window.planes;
        job->size = window.display;
        job->colorMatrix = window.colorMatrix;
        job->application = window.application;
        job->slot = &slot;
        job->pixels = slot.pixels;
        job->gpu = slot.gpu;
        if (host.renderer->submit(job)) window.job = std::move(job);
        break;
    }
    return false;
}

// Children are synchronized, so their state lands with the next root commit.
void apply(Host& host, Window& p, std::vector<Draw>& draws) {
    extent pixels = pixelSize(p);
    // Letterbox as scene_point does, then convert host pixels to logical units.
    double fx = double(pixels.width) / p.display.width;
    double fy = double(pixels.height) / p.display.height;
    double f = std::min(fx, fy);
    double offsetX = (pixels.width - std::floor(p.display.width * f)) / 2;
    double offsetY = (pixels.height - std::floor(p.display.height * f)) / 2;
    double toLogicalX = double(p.logical.width) / pixels.width;
    double toLogicalY = double(p.logical.height) / pixels.height;
    auto lx = [&](float x) { return int(std::lround((offsetX + x * f) * toLogicalX)); };
    auto ly = [&](float y) { return int(std::lround((offsetY + y * f) * toLogicalY)); };

    std::vector<uint64_t> order;
    for (auto& draw : draws) {
        const auto& bounds = draw.bounds;
        int left = lx(bounds.left), top = ly(bounds.top);
        int width = lx(bounds.right) - left, height = ly(bounds.bottom) - top;
        if (width <= 0 || height <= 0) {
            if (draw.imported) draw.imported->held.reset();
            continue;
        }
        auto& c = child(host, p, draw.id);
        if (draw.buffer) {
            wl_surface_attach(c.surface, draw.buffer, 0, 0);
            wl_surface_damage(c.surface, 0, 0, INT32_MAX, INT32_MAX);
            c.shown = draw.attachment;
            c.parked = false;
        }
        if (c.x != left || c.y != top) {
            wl_subsurface_set_position(c.subsurface, left, top);
            c.x = left;
            c.y = top;
        }
        const auto& rect = draw.source;
        wl_fixed_t x = wl_fixed_from_double(rect.left), y = wl_fixed_from_double(rect.top);
        wl_fixed_t source[4] = {x, y, wl_fixed_from_double(rect.right) - x,
                                      wl_fixed_from_double(rect.bottom) - y};
        if (memcmp(source, c.source, sizeof(source))) {
            wp_viewport_set_source(c.viewport, source[0], source[1], source[2], source[3]);
            memcpy(c.source, source, sizeof(source));
        }
        if (c.opaque != draw.opaque || (draw.opaque && (c.width != width || c.height != height))) {
            wl_region* region = nullptr;
            if (draw.opaque) {
                region = wl_compositor_create_region(host.compositor);
                wl_region_add(region, 0, 0, width, height);
            }
            wl_surface_set_opaque_region(c.surface, region);
            if (region) wl_region_destroy(region);
            c.opaque = draw.opaque;
        }
        if (c.width != width || c.height != height) {
            wp_viewport_set_destination(c.viewport, width, height);
            c.width = width;
            c.height = height;
        }
        wl_surface_commit(c.surface);
        order.push_back(draw.id);
    }
    for (auto it = p.children.begin(); it != p.children.end();) {
        auto& c = it->second;
        if (std::find(order.begin(), order.end(), it->first) != order.end()) {
            ++it;
            continue;
        }
        // Mir keeps the last buffer of an unmapped or destroyed surface until something
        // else draws, and we may need it back for that. Swap it for a clear pixel first.
        auto* clear = c.parked ? nullptr : colorBuffer(host, 0, 0);
        if (!clear) {
            destroyChild(c);
            it = p.children.erase(it);
            continue;
        }
        const wl_fixed_t pixel[4] = {0, 0, wl_fixed_from_int(1), wl_fixed_from_int(1)};
        memcpy(c.source, pixel, sizeof(pixel));
        wp_viewport_set_source(c.viewport, pixel[0], pixel[1], pixel[2], pixel[3]);
        wp_viewport_set_destination(c.viewport, 1, 1);
        c.width = c.height = 1;
        wl_surface_set_opaque_region(c.surface, nullptr);
        c.opaque = false;
        wl_surface_attach(c.surface, clear, 0, 0);
        wl_surface_damage(c.surface, 0, 0, INT32_MAX, INT32_MAX);
        wl_surface_commit(c.surface);
        c.shown.reset();
        c.parked = true;
        p.layout = true; // destroy it with the next frame
        ++it;
    }
    if (order != p.order) {
        wl_surface* below = p.root;
        for (auto id : order) {
            auto& c = p.children[id];
            wl_subsurface_place_above(c.subsurface, below);
            below = c.surface;
        }
        p.order = std::move(order);
    }
}

void dropCallbacks(Window& p) {
    for (auto*& callback : p.callbacks)
        if (auto* old = std::exchange(callback, nullptr)) wl_callback_destroy(old);
}

void frameDone(void* data, wl_callback*, uint32_t) {
    auto& p = *static_cast<Window*>(data);
    dropCallbacks(p);
    p.withheld = false;
    const auto delay = android::elapsedRealtime() - p.committedAt;
    if (delay < 50 && p.activated && !p.conn->monotonic) p.seen = systemTime();
}
const wl_callback_listener frameListener = {frameDone};

const wp_presentation_feedback_listener feedbackListener = {
    .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) {},
    .presented = [](void* data, struct wp_presentation_feedback* feedback, uint32_t high, uint32_t low,
                    uint32_t nanos, uint32_t, uint32_t, uint32_t, uint32_t flags) {
        auto& p = *static_cast<Window*>(data);
        std::erase(p.feedback, feedback);
        wp_presentation_feedback_destroy(feedback);
        if (p.activated && p.conn->monotonic && (flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC))
            p.seen = ((int64_t(high) << 32) | low) * 1000000000LL + nanos;
    },
    .discarded = [](void* data, struct wp_presentation_feedback* feedback) {
        std::erase(static_cast<Window*>(data)->feedback, feedback);
        wp_presentation_feedback_destroy(feedback);
    }};

void probeDone(void* data, wl_callback* callback, uint32_t) {
    auto& p = *static_cast<Window*>(data);
    wl_callback_destroy(callback);
    p.probe = nullptr;
    const auto now = android::elapsedRealtime();
    const bool slow = now - p.probedAt >= 80;
    p.fast = slow ? 0 : p.fast + 1;
    // While dark Mir works in slow ticks, and one probe may just catch a tick.
    if (p.dark && !slow && p.fast < 3) {
        p.probedAt = 0;
        return;
    }
    if (!slow) p.slowSince = 0;
    else if (!p.slowSince) p.slowSince = now;
    p.dark = p.slowSince && now - p.slowSince >= 2000;
    // Probing needs the root for itself.
    if (p.dark && p.onRoot) p.layout = true;
}
const wl_callback_listener probeListener = {probeDone};

// The caller commits. Without a buffer Mir answers from a timer instead.
void probeHost(Window& p) {
    const auto now = android::elapsedRealtime();
    if (!lomiri || p.probe || (p.onRoot && !p.rootFresh) || now < p.probedAt + (p.dark ? 500 : 250)) return;
    // A pause in drawing says nothing about the screen.
    if (!p.dark && now > p.probedAt + 1000) p.slowSince = 0;
    p.probedAt = now;
    if (!p.onRoot) {
        wl_surface_attach(p.root, p.conn->fill, 0, 0);
        wl_surface_damage(p.root, 0, 0, 1, 1);
    }
    p.probe = wl_surface_frame(p.root);
    wl_callback_add_listener(p.probe, &probeListener, &p);
}

void commitRoot(Window& p) {
    p.committedAt = android::elapsedRealtime();
    // wlroots sends no events for a surface that opaque ones cover, as they do the root.
    auto* top = p.order.empty() ? p.root : p.children.at(p.order.back()).surface;
    if (p.conn->monotonic && p.activated && p.feedback.size() < 4) {
        p.feedback.push_back(wp_presentation_feedback(p.conn->timing, top));
        wp_presentation_feedback_add_listener(p.feedback.back(), &feedbackListener, &p);
    }
    p.callbacks[0] = wl_surface_frame(p.root);
    if (top != p.root) p.callbacks[1] = wl_surface_frame(top);
    for (auto* callback : p.callbacks)
        if (callback) wl_callback_add_listener(callback, &frameListener, &p);
    if (top != p.root) wl_surface_commit(top);
    probeHost(p);
    wl_surface_commit(p.root);
    p.input.application = p.application;
    p.input.target.display = p.display;
    p.input.target.surface = p.logical;
    p.input.target.pixels = pixelSize(p);
    p.frame++;
    p.published = true;
}

void preferredScale(void* data, wp_fractional_scale_v1*, uint32_t scale) {
    auto& p = *static_cast<Window*>(data);
    if (!scale || scale > 960 || scale == p.scale) return;
    p.scale = scale;
    p.layout = true;
    info("direct scale %u/120", scale);
}

void configure(void* data, xdg_surface* xdg, uint32_t serial) {
    auto& p = *static_cast<Window*>(data);
    xdg_surface_ack_configure(xdg, serial);
    extent size = p.logical;
    if (p.proposed.width > 0) size.width = p.proposed.width;
    if (p.proposed.height > 0) size.height = p.proposed.height;
    if (p.proposed.width > 0 && p.proposed.height > 0) p.sized = true;
    if (!p.configured) p.configuredAt = android::elapsedRealtime();
    if (!p.configured || size.width != p.logical.width || size.height != p.logical.height) {
        p.logical = size;
        wp_viewport_set_destination(p.rootViewport, size.width, size.height);
        info("direct surface %dx%d", size.width, size.height);
    }
    p.configured = true;
    p.layout = true;
    p.activationPending = p.proposedActive && (!p.activated || p.activationPending);
    if (p.proposedActive != p.activated)
        info("host %s %s", p.proposedActive ? "activated" : "deactivated", p.package.c_str());
    if (p.proposedActive && !p.activated) p.activatedAt = android::elapsedRealtime();
    p.activated = p.proposedActive;
    p.suspended = p.proposedSuspended;
}

void resize(void* data, xdg_toplevel*, int32_t width, int32_t height, wl_array* states) {
    auto& p = *static_cast<Window*>(data);
    p.proposed = {std::clamp(width, 0, 8192), std::clamp(height, 0, 8192)};
    auto first = static_cast<const uint32_t*>(states->data);
    p.proposedActive = false;
    p.proposedSuspended = false;
    for (size_t i = 0; i < states->size / sizeof(*first); ++i) {
        p.proposedActive |= first[i] == XDG_TOPLEVEL_STATE_ACTIVATED;
        p.proposedSuspended |= first[i] == XDG_TOPLEVEL_STATE_SUSPENDED;
    }
}

void stop(void* data, xdg_toplevel*) {
    static_cast<Window*>(data)->closing = true;
}

void ping(void*, xdg_wm_base* shell, uint32_t serial) {
    xdg_wm_base_pong(shell, serial);
}

void global(void* data, wl_registry* registry, uint32_t name, const char* type, uint32_t version) {
    auto& p = *static_cast<Host*>(data);
    auto bind = [&](const wl_interface* interface, uint32_t wanted) {
        return wl_registry_bind(registry, name, interface, std::min(version, wanted));
    };
    if (!strcmp(type, "wl_compositor"))
        p.compositor = static_cast<wl_compositor*>(bind(&wl_compositor_interface, 4));
    else if (!strcmp(type, "wl_subcompositor"))
        p.subcompositor = static_cast<wl_subcompositor*>(bind(&wl_subcompositor_interface, 1));
    else if (!strcmp(type, "wl_shm"))
        p.shm = static_cast<wl_shm*>(bind(&wl_shm_interface, 1));
    else if (!strcmp(type, "xdg_wm_base")) {
        static const xdg_wm_base_listener pings = {ping};
        p.shell = static_cast<xdg_wm_base*>(bind(&xdg_wm_base_interface, 6));
        xdg_wm_base_add_listener(p.shell, &pings, &p);
    } else if (!strcmp(type, "xdg_activation_v1"))
        p.activation = static_cast<xdg_activation_v1*>(bind(&xdg_activation_v1_interface, 1));
    else if (!strcmp(type, "wp_viewporter"))
        p.viewporter = static_cast<wp_viewporter*>(bind(&wp_viewporter_interface, 1));
    else if (!strcmp(type, "wp_fractional_scale_manager_v1"))
        p.scales = static_cast<wp_fractional_scale_manager_v1*>(
                bind(&wp_fractional_scale_manager_v1_interface, 1));
    else if (gralloc == Gralloc::Wlegl && !strcmp(type, "android_wlegl"))
        p.wlegl = static_cast<android_wlegl*>(bind(&android_wlegl_interface, 1));
    else if ((gralloc == Gralloc::Gbm || gralloc == Gralloc::Cros) &&
             !strcmp(type, "zwp_linux_dmabuf_v1") && version >= 3) {
        static const zwp_linux_dmabuf_v1_listener formats = {
            [](void*, zwp_linux_dmabuf_v1*, uint32_t) {},
            [](void* data, zwp_linux_dmabuf_v1*, uint32_t format, uint32_t hi, uint32_t lo) {
                static_cast<Host*>(data)->modifiers[format].push_back(uint64_t(hi) << 32 | lo);
            }};
        p.dmabuf = static_cast<zwp_linux_dmabuf_v1*>(bind(&zwp_linux_dmabuf_v1_interface, 3));
        zwp_linux_dmabuf_v1_add_listener(p.dmabuf, &formats, &p);
    }
    else if (!strcmp(type, "wl_output")) {
        static const wl_output_listener events = {
            .geometry = [](void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t,
                           const char*, const char*, int32_t) {},
            .mode = [](void* data, wl_output*, uint32_t flags, int32_t width, int32_t height,
                       int32_t rate) {
                auto& monitor = *static_cast<Host::Monitor*>(data);
                if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
                monitor.size = {width, height};
                // In mHz. Virtual outputs can report nonsense.
                if (rate >= 20000 && rate <= 500000) monitor.period = 1000000000000LL / rate;
            },
            .done = [](void*, wl_output*) {},
            .scale = [](void* data, wl_output*, int32_t scale) {
                static_cast<Host::Monitor*>(data)->scale = std::clamp(scale, 1, 8);
            }};
        auto& monitor = p.monitors[name];
        monitor.handle = static_cast<wl_output*>(bind(&wl_output_interface, 2));
        wl_output_add_listener(monitor.handle, &events, &monitor);
    } else if (!strcmp(type, "mir_shell_v1") && version >= 2) {
        p.mir = static_cast<mir_shell_v1*>(bind(&mir_shell::interface, 2));
    } else if (!strcmp(type, "wp_presentation")) {
        static const wp_presentation_listener clocks = {
            [](void* data, wp_presentation*, uint32_t id) {
                static_cast<Host*>(data)->monotonic = id == CLOCK_MONOTONIC;
            }};
        p.timing = static_cast<wp_presentation*>(bind(&wp_presentation_interface, 1));
        wp_presentation_add_listener(p.timing, &clocks, &p);
    }
    else if (!strcmp(type, "wl_data_device_manager") && !p.probe && !p.clipboard.manager) {
        p.clipboard.manager = static_cast<wl_data_device_manager*>(
                bind(&wl_data_device_manager_interface, 3));
        p.clipboard.watch(p.seat.handle);
    } else if (!strcmp(type, "wl_seat") && !p.probe && !p.seat.handle) {
        seat_bind(&p.seat, registry, name);
        p.clipboard.watch(p.seat.handle);
    }
}

void globalRemoved(void* data, wl_registry*, uint32_t name) {
    auto& p = *static_cast<Host*>(data);
    if (name == p.seat.name) {
        p.clipboard.disconnect();
        seat_close(&p.seat);
    }
    if (auto it = p.monitors.find(name); it != p.monitors.end()) {
        wl_output_destroy(it->second.handle);
        p.monitors.erase(it);
    }
}

// The rate of the window's output, or the fastest one before it is on any.
int64_t hostPeriod(const Host& host, const wl_output* output) {
    int64_t fastest = 0;
    for (const auto& [name, monitor] : host.monitors) {
        if (!monitor.period) continue;
        if (monitor.handle == output) return monitor.period;
        if (!fastest || monitor.period < fastest) fastest = monitor.period;
    }
    return fastest;
}

void destroyGlobals(Host& host);

// Only the startup probe waits for a roundtrip.
bool syncHost(wl_display* display, int64_t deadline) {
    auto* callback = wl_display_sync(display);
    if (!callback) return false;
    bool done = false;
    static const wl_callback_listener listener = {
        [](void* data, wl_callback*, uint32_t) { *static_cast<bool*>(data) = true; }};
    wl_callback_add_listener(callback, &listener, &done);
    while (!done) {
        if (wl_display_dispatch_pending(display) < 0 || done) break;
        pollfd fd{wl_display_get_fd(display), POLLIN, 0};
        if (wl_display_flush(display) < 0) {
            if (errno != EAGAIN) break;
            fd.events |= POLLOUT;
        }
        auto remaining = deadline - android::elapsedRealtime();
        if (remaining <= 0) break;
        int ready = poll(&fd, 1, remaining);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0 || (fd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
        if ((fd.revents & POLLIN) && wl_display_dispatch(display) < 0) break;
    }
    wl_callback_destroy(callback);
    return done && !wl_display_get_error(display);
}

// Discover globals on the normal event loop. The initial xdg configure
// also orders the dma-buf format events after the registry binds.
bool connectHost(Host& host) {
    static const wl_registry_listener globals = {global, globalRemoved};
    static const wl_callback_listener done = {
        [](void* data, wl_callback* callback, uint32_t) {
            static_cast<Host*>(data)->discovery = nullptr;
            wl_callback_destroy(callback);
        }};
    host.display = wl_display_connect(nullptr);
    if (!host.display) return false;
    host.registry = wl_display_get_registry(host.display);
    if (!host.registry) return false;
    wl_registry_add_listener(host.registry, &globals, &host);
    host.discovery = wl_display_sync(host.display);
    if (!host.discovery) return false;
    wl_callback_add_listener(host.discovery, &done, &host);
    return true;
}

void closeHost(Host& host) {
    if (!host.display) return;
    host.clipboard.disconnect();
    if (host.clipboard.manager) wl_data_device_manager_destroy(host.clipboard.manager);
    seat_close(&host.seat);
    for (auto& entry : host.imports) wl_buffer_destroy(entry.second.buffer);
    host.imports.clear();
    for (auto& [argb, buffer] : host.colors)
        if (buffer) wl_buffer_destroy(buffer);
    host.colors.clear();
    if (host.discovery) wl_callback_destroy(host.discovery);
    if (host.registry) destroyGlobals(host);
    wl_display_flush(host.display);
    wl_display_disconnect(host.display);
    host.display = nullptr;
}

void sendOrientations(Window& window) {
    if (!window.mir) return;
    mir_shell::setOrientations(window.mir, window.orientations);
    info("%s allows orientations %x", window.package.c_str(), window.orientations);
}

bool createWindow(Window& window, int32_t id) {
    auto& host = *window.conn;
    if (!host.compositor || !host.subcompositor || !host.shm || !host.shell || !host.viewporter)
        return false;
    host.fill = createFill(host);
    if (!host.fill) return false;
    static const xdg_surface_listener configs = {configure};
    static const xdg_toplevel_listener events = {
        .configure = resize,
        .close = stop,
        .configure_bounds = [](void*, xdg_toplevel*, int32_t, int32_t) {},
        .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) {}};
    static const wp_fractional_scale_v1_listener scales = {preferredScale};
    window.root = wl_compositor_create_surface(host.compositor);
    window.activation = host.activation;
    if (id) window.input.enable();
    static const wl_surface_listener places = {
        .enter = [](void* data, wl_surface*, wl_output* output) {
            auto* input = reinterpret_cast<CardInput*>(data);
            static_cast<Window*>(input->window)->monitor = output;
        },
        .leave = [](void*, wl_surface*, wl_output*) {}};
    window.input.window = &window;
    if (id) host.clipboard.input = &window.input;
    wl_surface_add_listener(window.root, &places, &window.input.target);
    window.rootViewport = wp_viewporter_get_viewport(host.viewporter, window.root);
    if (host.scales) {
        window.fractional = wp_fractional_scale_manager_v1_get_fractional_scale(
                host.scales, window.root);
        wp_fractional_scale_v1_add_listener(window.fractional, &scales, &window);
    }
    window.xdg = xdg_wm_base_get_xdg_surface(host.shell, window.root);
    xdg_surface_add_listener(window.xdg, &configs, &window);
    window.top = xdg_surface_get_toplevel(window.xdg);
    xdg_toplevel_add_listener(window.top, &events, &window);
    auto appId = id ? "waydroid." + window.package : "waydroid.wayflinger";
    // Lomiri parses underscores as Click app IDs and cannot resolve these desktop files.
    if (lomiri && (!id || appId.find('_') != std::string::npos)) appId = "Waydroid";
    xdg_toplevel_set_app_id(window.top, appId.c_str());
    xdg_toplevel_set_title(window.top, id ? window.package.c_str() : "Waydroid");
    // Mir drops clients that do this once the window is up.
    if (host.mir) window.mir = mir_shell::regularSurface(host.mir, window.root);
    if (window.orientations) sendOrientations(window);
    wl_surface_commit(window.root);
    info("direct created card=%d package=%s", id, window.package.c_str());
    return true;
}

using Windows = std::map<int32_t, Window>;

void destroyWindow(Shared& shared, Windows& windows, Window& window) {
    if (!window.conn) return;
    auto& host = *window.conn;
    // A raise can borrow this connection's input serial for another window's token.
    for (auto& [id, other] : windows) {
        if (other.token && (&other == &window || other.tokenHost == &host)) {
            xdg_activation_token_v1_destroy(other.token);
            other.token = nullptr;
        }
    }
    if (!window.root) {
        closeHost(host);
        return;
    }
    seat_forget(&host.seat, &window.input.target);
    for (auto& [id, child] : window.children) destroyChild(child);
    dropCallbacks(window);
    if (window.probe) wl_callback_destroy(std::exchange(window.probe, nullptr));
    window.dark = false;
    window.slowSince = 0;
    for (auto* feedback : window.feedback) wp_presentation_feedback_destroy(feedback);
    window.feedback.clear();
    if (window.mir) mir_shell::destroy(std::exchange(window.mir, nullptr));
    xdg_toplevel_destroy(window.top);
    xdg_surface_destroy(window.xdg);
    if (window.fractional) wp_fractional_scale_v1_destroy(window.fractional);
    wp_viewport_destroy(window.rootViewport);
    wl_surface_destroy(window.root);
    window.slots[0].clear();
    window.slots[1].clear();
    seat_close(&host.seat);
    if (!wl_display_get_error(host.display) &&
        std::any_of(host.imports.begin(), host.imports.end(),
                    [](const auto& entry) { return bool(entry.second.held); })) {
        // Keep releases on the event loop so closing one card never stalls another.
        shared.retiring.push_back({std::move(window.conn), android::elapsedRealtime() + 500});
    } else {
        closeHost(host);
    }
}

// Mir issues tokens to the focused connection. Pointer enter on a background
// card can be more recent than keyboard focus on the active one.
void requestRaise(Windows& windows, Window& window) {
    if (!window.activation || window.token || window.activated) return;
    Host* from = window.conn.get();
    wl_surface* focused = window.root;
    for (auto& [id, other] : windows) {
        if (!other.activated || !other.conn->activation) continue;
        from = other.conn.get();
        focused = other.root;
        break;
    }
    static const xdg_activation_token_v1_listener listener = {
        [](void* data, xdg_activation_token_v1* token, const char* value) {
            auto& w = *static_cast<Window*>(data);
            info("raise %s: %s", w.package.c_str(), w.activated ? "already active" : "activating");
            if (!w.activated) xdg_activation_v1_activate(w.activation, value, w.root);
            xdg_activation_token_v1_destroy(token);
            w.token = nullptr;
        }};
    window.token = xdg_activation_v1_get_activation_token(from->activation);
    window.tokenHost = from;
    xdg_activation_token_v1_add_listener(window.token, &listener, &window);
    if (from->seat.serial && from->seat.handle)
        xdg_activation_token_v1_set_serial(window.token, from->seat.serial, from->seat.handle);
    xdg_activation_token_v1_set_surface(window.token, focused);
    xdg_activation_token_v1_commit(window.token);
}

// The host's "waydroid app launch --wait" follows the package across all its cards.
void publishWindows(Shared& host, const Windows& windows) {
    std::set<std::string> apps;
    int count = 0;
    for (const auto& [id, window] : windows) {
        if (!window.published) continue;
        ++count;
        if (id) apps.insert(window.package);
    }
    for (const auto& app : host.openApps)
        if (!apps.count(app)) __system_property_set(("waydroid.open." + app).c_str(), "0");
    for (const auto& app : apps)
        if (!host.openApps.count(app)) __system_property_set(("waydroid.open." + app).c_str(), "1");
    host.openApps = std::move(apps);
    if (count != host.openWindows) {
        __system_property_set("waydroid.open_windows", std::to_string(count).c_str());
        host.openWindows = count;
    }
}

bool updateWindows(Shared& shared, Windows& windows, std::vector<DirectWindow>& scenes) {
    bool removed = false;
    for (auto it = windows.begin(); it != windows.end();) {
        auto exists = [&](const DirectWindow& scene) { return scene.card == it->first; };
        if (std::any_of(scenes.begin(), scenes.end(), exists)) {
            ++it;
        } else {
            destroyWindow(shared, windows, it->second);
            it = windows.erase(it);
            removed = true;
        }
    }
    for (auto& scene : scenes) {
        if (scene.card && scene.planes.empty() && !windows.count(scene.card)) continue;
        auto [it, created] = windows.try_emplace(scene.card);
        auto& window = it->second;
        // A hidden or restarting app draws nothing. Keep its last frame, as the
        // HWC path does with task snapshots, instead of an empty window.
        if (scene.card && scene.planes.empty() && !window.planes.empty()) scene.planes = window.planes;
        // A host that leaves the size to the client gets the size of a sibling.
        for (const auto& [id, other] : windows)
            if (created && &other != &window && other.configured && other.sized) {
                window.logical = other.logical;
                window.sized = true;
            }
        if (created) window.package = std::move(scene.package);
        // A new window is raised once it has shown a frame: the host cannot activate
        // a surface it has not mapped.
        window.raisePending |= scene.raise;
        if (window.raisePending && window.frame) {
            window.raisePending = false;
            requestRaise(windows, window);
        }
        if (window.orientations != scene.orientations) {
            window.orientations = scene.orientations;
            sendOrientations(window);
            window.layout = true; // applied by the next commit
        }
        if (window.display.width == scene.size.width && window.display.height == scene.size.height &&
            window.application == scene.application && window.planes == scene.planes &&
            window.colorMatrix == scene.colorMatrix)
            continue;
        window.display = scene.size;
        window.colorMatrix = scene.colorMatrix;
        window.planes = std::move(scene.planes);
        window.application = std::move(scene.application);
        window.layout = true;
    }
    return removed;
}

void logLoss(const Window& window) {
    auto* display = window.conn->display;
    const wl_interface* interface = nullptr;
    uint32_t object = 0;
    int error = wl_display_get_error(display);
    if (!error) error = EPIPE;
    uint32_t code = error == EPROTO ? wl_display_get_protocol_error(display, &interface, &object) : 0;
    info("host dropped the connection of %s: %s %s@%u code %u",
         window.package.empty() ? "full UI" : window.package.c_str(), strerror(error),
         interface ? interface->name : "-", object, code);
}

// Only xdg_toplevel.close removes an Android task. Keep the latest scene
// and launch-wait property across connection failures.
void retry(Shared& shared, Windows& windows, int32_t id) {
    auto& window = windows.at(id);
    auto now = android::elapsedRealtime();
    Window next;
    next.package = std::move(window.package);
    next.display = window.display;
    next.colorMatrix = window.colorMatrix;
    next.planes = std::move(window.planes);
    next.application = std::move(window.application);
    next.raisePending = window.raisePending || window.activated;
    next.orientations = window.orientations;
    next.hidden = window.hidden;
    next.logical = window.logical;
    next.sized = window.sized;
    next.published = window.published;
    next.status = window.status;
    next.status.losses++;
    if (!window.configured || now - window.configuredAt < 10000) next.losses = window.losses;
    next.losses = std::min(next.losses + 1, 7u);
    int delay = next.losses == 1 && window.configured ? 0 : 50 << (next.losses - 1);
    next.retryAt = now + delay;
    info("retrying card %d in %d ms", id, delay);
    destroyWindow(shared, windows, window);
    window = std::move(next);
}

void pollUntil(int& timeout, int64_t deadline) {
    int remaining = std::max<int64_t>(0, deadline - android::elapsedRealtime());
    timeout = timeout < 0 ? remaining : std::min(timeout, remaining);
}

void connectWindows(Shared& shared, Windows& windows, int& timeout) {
    for (auto& [id, window] : windows) {
        if (window.configured) continue;
        auto now = android::elapsedRealtime();
        if (now < window.retryAt) {
            pollUntil(timeout, window.retryAt);
            continue;
        }
        if (!window.conn) {
            window.conn = std::make_unique<Host>();
            window.conn->renderer = &shared.renderer;
            window.connectBy = now + 2000;
            if (!connectHost(*window.conn)) {
                retry(shared, windows, id);
                pollUntil(timeout, window.retryAt);
                continue;
            }
        }
        if (now >= window.connectBy ||
            (!window.conn->discovery && !window.root && !createWindow(window, id))) {
            retry(shared, windows, id);
            pollUntil(timeout, window.retryAt);
            continue;
        }
        pollUntil(timeout, window.connectBy);
    }
}

// The host turned the screen: one jump to the other shape. Dragging a corner
// past a square moves only a few pixels at a time.
bool turned(extent from, extent to) {
    return from.width > 0 && (from.width > from.height) != (to.width > to.height) &&
           std::abs(from.width - to.width) > from.width / 4 &&
           std::abs(from.height - to.height) > from.height / 4;
}

// Modes keep the shape of the panel when the shell turns the screen.
bool turnedFromPanel(const Window& window, extent size) {
    if (!window.conn) return false;
    for (const auto& [name, monitor] : window.conn->monitors) {
        if (monitor.handle != window.monitor && window.conn->monitors.size() > 1) continue;
        return monitor.size.width > 0 && size.width != size.height &&
               (monitor.size.width > monitor.size.height) != (size.width > size.height);
    }
    return false;
}

void notifyOrganizer(Shared& shared, const DirectSource& source, int32_t id, Window& window,
                     int& timeout) {
    if (window.closing) {
        // Keep the toplevel alive until WMS confirms removal of its area.
        window.closing = false;
        source.cardEvent(id, CardEvent::Close, {}, false);
        return;
    }
    if (!window.configured) return;
    // Mir can take back a suspended state right away while windows are restacked.
    if (!window.unseen()) window.unseenAt = 0;
    else if (!window.unseenAt) window.unseenAt = android::elapsedRealtime();
    if (window.unseen() && !window.hidden && android::elapsedRealtime() < window.unseenAt + 200) {
        pollUntil(timeout, window.unseenAt + 200);
        return;
    }
    if (window.hidden != window.unseen()) {
        window.hidden = window.unseen();
        info("card %s %s", window.package.c_str(), window.hidden ? "hidden" : "shown");
        window.shownAt = window.hidden ? 0 : android::elapsedRealtime();
        if (window.hidden && window.conn) seat_cancel_touch(&window.conn->seat);
        source.cardEvent(id, window.hidden ? CardEvent::Hide : CardEvent::Show, {}, false);
    }
    if (window.hidden) return;
    auto size = pixelSize(window);
    // A placeholder size would resize the area and grow Android's display.
    if (window.sized &&
        (size.width != window.requested.width || size.height != window.requested.height)) {
        const bool turn = turned(window.requested, size);
        window.requested = size;
        source.cardEvent(id, CardEvent::Resize, size, turnedFromPanel(window, size));
        // Turn the display right after the app, or Android lays everything out twice.
        // Not before it: WM drops the app's resize while the display changes.
        shared.turn |= turn && window.activated;
        if (source.fit) shared.fitAt = android::elapsedRealtime() + (turn ? 60 : 500);
    }
    if (window.activated && window.shownAt) {
        window.shownAt = 0;
        if (source.fit && shared.fitAt) shared.fitAt = android::elapsedRealtime() + 60;
    }
    if (window.activationPending) {
        window.activationPending = false;
        if (window.conn) seat_wake(&window.conn->seat);
        source.cardEvent(id, CardEvent::Activate, {}, false);
    }
}

void pollRetiring(Shared& shared, std::vector<pollfd>& fds, int& timeout) {
    auto now = android::elapsedRealtime();
    std::erase_if(shared.retiring, [&](const Shared::RetiringHost& closing) {
        auto& host = *closing.host;
        bool held = std::any_of(host.imports.begin(), host.imports.end(),
                               [](const auto& entry) { return bool(entry.second.held); });
        if (held && now < closing.deadline && !wl_display_get_error(host.display)) return false;
        if (held && !wl_display_get_error(host.display)) info("timed out draining card buffers");
        closeHost(host);
        return true;
    });
    for (const auto& closing : shared.retiring) {
        auto* display = closing.host->display;
        pollfd fd{wl_display_get_fd(display), POLLIN, 0};
        if (wl_display_flush(display) < 0 && errno == EAGAIN) fd.events |= POLLOUT;
        fds.push_back(fd);
        pollUntil(timeout, closing.deadline);
    }
}

void dispatchRetiring(Shared& shared, const pollfd* fds) {
    for (size_t i = 0; i < shared.retiring.size(); ++i) {
        auto& closing = shared.retiring[i];
        if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) closing.deadline = 0;
        else if (fds[i].revents & POLLIN) wl_display_dispatch(closing.host->display);
    }
}

int run(Shared& shared, const DirectSource& source, Windows& windows) {
    for (;;) {
        std::vector<DirectWindow> scenes;
        int status = source.collect(scenes);
        if (status && status != -EAGAIN) return status;
        bool changed = shared.openWindows < 0;
        if (!status) changed |= updateWindows(shared, windows, scenes);
        unsigned frame = 0;
        int timeout = -1;
        connectWindows(shared, windows, timeout);
        if (auto id = stalledCard.exchange(-1); id >= 0 && windows.count(id))
            windows[id].stalledUntil = android::elapsedRealtime() + 3000;
        // WM queues each card's resize behind the previous one, so the card in front goes first.
        for (auto& [id, window] : windows)
            if (id && window.activated) notifyOrganizer(shared, source, id, window, timeout);
        for (auto& [id, window] : windows) {
            if (window.activationPending) {
                window.withheld = window.dark = false;
                window.slowSince = 0;
            }
            if (window.dark && !window.onRoot) {
                probeHost(window);
                if (window.probe) wl_surface_commit(window.root);
                else pollUntil(timeout, window.probedAt + 500);
            }
            if (id && window.callbacks[0] && !window.unseen()) {
                // A focused window gets none while the screen is off.
                auto due = window.activated ? std::max(window.committedAt, window.activatedAt) + 3000
                                            : window.committedAt + 1000;
                window.withheld = android::elapsedRealtime() >= due;
                if (!window.withheld) pollUntil(timeout, due);
            }
            if (id) {
                if (!window.activated) notifyOrganizer(shared, source, id, window, timeout);
                auto& state = window.status;
                if (state.active != window.activated || state.suspended != window.unseen() ||
                    (state.mapped && !window.frame)) {
                    state.active = window.activated;
                    state.suspended = window.unseen();
                    state.mapped = window.frame != 0;
                    if (source.report) source.report(id, state);
                }
            } else if (window.closing) {
                info("full UI window closed by the host");
                return 0;
            }
            if (!window.configured || window.callbacks[0] || (!window.layout && !window.job)) continue;
            if ((window.suspended || (window.dark && !window.onRoot)) && window.frame) continue;
            if (window.stalledUntil && android::elapsedRealtime() < window.stalledUntil) {
                pollUntil(timeout, window.stalledUntil);
                continue;
            }
            window.stalledUntil = 0;
            // Lomiri's first configure has no size; drawing then flashes the placeholder.
            auto remaining = window.configuredAt + 500 - android::elapsedRealtime();
            if (id && !window.sized && remaining > 0) {
                timeout = timeout < 0 ? remaining : std::min<int64_t>(timeout, remaining);
                continue;
            }
            auto& host = *window.conn;
            std::vector<Draw> draws;
            if (!stage(host, window, draws)) continue;
            changed |= !window.frame;
            const bool onRoot = fitsRoot(window, draws);
            window.rootFresh = false;
            if (onRoot ? draws[0].buffer != nullptr : window.onRoot || !window.frame) {
                wl_surface_attach(window.root, onRoot ? draws[0].buffer : host.fill, 0, 0);
                wl_surface_damage(window.root, 0, 0, INT32_MAX, INT32_MAX);
                window.rootFresh = true;
            }
            window.onRoot = onRoot;
            window.rootShown = onRoot ? draws[0].attachment : nullptr;
            if (onRoot) draws.clear();
            apply(host, window, draws);
            commitRoot(window);
            if (id && source.report) {
                window.status.logical = window.logical;
                window.status.mapped = true;
                window.status.frames++;
                source.report(id, window.status);
            }
            frame = window.frame;
        }
        if (changed && source.publish) publishWindows(shared, windows);
        for (auto& [id, window] : windows)
            if (window.conn) collectImports(*window.conn);
        if (shared.fitAt && android::elapsedRealtime() >= shared.fitAt) {
            extent size{}, front{};
            for (const auto& [id, window] : windows)
                if (id && window.activated && !window.hidden) front = window.requested;
            // A window about to be covered may still have the old shape.
            const bool turn = std::exchange(shared.turn, false) && front.width > 0;
            int64_t again = turn ? android::elapsedRealtime() + 1000 : 0;
            for (const auto& [id, window] : windows) {
                if (!id || window.hidden) continue;
                if (turn && (window.requested.width > window.requested.height) !=
                                    (front.width > front.height)) continue;
                // Lomiri uncovers every window for some seconds when the screen turns.
                if (window.shownAt && android::elapsedRealtime() < window.shownAt + 5000) {
                    again = std::max(again, window.shownAt + 5000);
                    continue;
                }
                size.width = std::max(size.width, window.requested.width);
                size.height = std::max(size.height, window.requested.height);
            }
            source.fit(size, turn);
            // Desktop windows can really differ in shape, so look again later.
            shared.fitAt = again;
        }
        if (shared.fitAt) pollUntil(timeout, shared.fitAt);
        if ((!status || frame) && !source.submitted(frame)) {
            info("presentation stopped by the service");
            break;
        }
        if (auto id = droppedCard.exchange(-1); id >= 0 && windows.count(id) && windows[id].conn) {
            info("dropping the connection of card %d", id);
            shutdown(wl_display_get_fd(windows[id].conn->display), SHUT_RDWR);
        }
        std::vector<pollfd> fds = {{source.fd, POLLIN, 0}, {shared.renderer.fd, POLLIN, 0}};
        std::vector<Window*> owners;
        std::vector<int32_t> lost;
        for (auto& [id, window] : windows) {
            if (!window.conn) continue;
            auto& seat = window.conn->seat;
            if (window.activated && seat.keyboard_focus && seat.serial)
                window.conn->clipboard.publish(seat.serial);
            if (id && seat_left_surface(&seat))
                window.conn->clipboard.startDrag(window.root, seat.press_serial);
            pollfd fd = {wl_display_get_fd(window.conn->display), POLLIN, 0};
            if (wl_display_flush(window.conn->display) < 0) {
                if (errno != EAGAIN) {
                    logLoss(window);
                    lost.push_back(id);
                    continue;
                }
                fd.events |= POLLOUT;
            }
            fds.push_back(fd);
            owners.push_back(&window);
        }
        if (!lost.empty()) timeout = 0;
        size_t firstRetiring = fds.size();
        pollRetiring(shared, fds, timeout);
        size_t firstTransfer = fds.size();
        clipboard::pollTransfers(fds, timeout);
        if (poll(fds.data(), fds.size(), timeout) < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        clipboard::dispatch(fds.data() + firstTransfer);
        dispatchRetiring(shared, fds.data() + firstRetiring);
        auto reportRefresh = [&](Window& window) {
            if (!source.refresh || !window.conn || !window.activated) return;
            source.refresh(hostPeriod(*window.conn, window.monitor),
                           std::exchange(window.seen, 0));
        };
        for (size_t i = 0; i < owners.size(); ++i) {
            auto& fd = fds[i + 2];
            bool failed = fd.revents & (POLLERR | POLLHUP | POLLNVAL);
            if (!failed && (fd.revents & POLLIN))
                failed = wl_display_dispatch(owners[i]->conn->display) < 0;
            if (!failed) {
                reportRefresh(*owners[i]);
                continue;
            }
            logLoss(*owners[i]);
            for (auto& [id, window] : windows)
                if (&window == owners[i]) lost.push_back(id);
        }
        for (auto id : lost) retry(shared, windows, id);
        if (fds[0].revents && !source.dispatch()) {
            info("wake channel closed");
            break;
        }
        eventfd_t count;
        if (fds[1].revents && eventfd_read(shared.renderer.fd, &count) < 0 && errno != EAGAIN)
            return -errno;
    }
    return 0;
}

void destroyGlobals(Host& host) {
    for (auto& [name, monitor] : host.monitors) wl_output_destroy(monitor.handle);
    host.monitors.clear();
    if (host.timing) wp_presentation_destroy(host.timing);
    if (host.mir) mir_shell::destroy(host.mir);
    if (host.fill) wl_buffer_destroy(host.fill);
    if (host.scales) wp_fractional_scale_manager_v1_destroy(host.scales);
    if (host.wlegl) android_wlegl_destroy(host.wlegl);
    if (host.dmabuf) zwp_linux_dmabuf_v1_destroy(host.dmabuf);
    if (host.viewporter) wp_viewporter_destroy(host.viewporter);
    if (host.activation) xdg_activation_v1_destroy(host.activation);
    if (host.shell) xdg_wm_base_destroy(host.shell);
    if (host.shm) wl_shm_destroy(host.shm);
    if (host.subcompositor) wl_subcompositor_destroy(host.subcompositor);
    if (host.compositor) wl_compositor_destroy(host.compositor);
    wl_registry_destroy(host.registry);
    host.registry = nullptr;
}

}  // namespace

void dropConnection(int32_t card) {
    droppedCard = card;
}

void stallCard(int32_t card) {
    stalledCard = card;
}

Presentation choosePresentation(bool desktopHint, HostOutput* output) {
    lomiri = desktopHint;
    const char* forced = getenv("SF_PRESENT");
    if (forced && !strcmp(forced, "cpu")) return Presentation::Copy;
    if (forced && !strcmp(forced, "shm")) return Presentation::Shm;
    char type[PROP_VALUE_MAX] = {};
    __system_property_get("ro.hardware.gralloc", type);
    if (!strcmp(type, "gbm")) gralloc = Gralloc::Gbm;
    else if (!strncmp(type, "minigbm", 7)) gralloc = Gralloc::Cros;
    else if (!strcmp(type, "android")) gralloc = Gralloc::Wlegl;
    // The choice holds for the whole service, so ask the host once up front.
    static const wl_registry_listener globals = {global, globalRemoved};
    Host p;
    p.probe = true;
    wl_display* display = wl_display_connect(nullptr);
    if (!display) {
        __android_log_print(ANDROID_LOG_ERROR, "Wayflinger", "no Wayland display at %s/%s: %s",
                            getenv("XDG_RUNTIME_DIR") ?: "", getenv("WAYLAND_DISPLAY") ?: "",
                            strerror(errno));
        return Presentation::Copy;
    }
    p.registry = wl_display_get_registry(display);
    wl_registry_add_listener(p.registry, &globals, &p);
    auto deadline = android::elapsedRealtime() + 500;
    bool windows = syncHost(display, deadline) && syncHost(display, deadline) &&
            p.compositor && p.subcompositor && p.shm && p.shell && p.viewporter;
    if (output && !p.monitors.empty()) {
        const auto& first = p.monitors.begin()->second;
        *output = {hostPeriod(p, nullptr), first.size, first.scale};
    }
    bool imports = p.wlegl || !p.modifiers.empty();
    destroyGlobals(p);
    wl_display_disconnect(display);
    if (!windows) return Presentation::Copy;
    if (imports) return Presentation::Direct;
    gralloc = Gralloc::None;
    return Presentation::Shm;
}

int presentDirect(const DirectSource& source) {
    Shared shared;
    Windows windows;
    int status = run(shared, source, windows);
    if (status) info("direct presenter: %s", strerror(-status));
    for (auto& [id, window] : windows) destroyWindow(shared, windows, window);
    windows.clear();
    while (!shared.retiring.empty()) {
        std::vector<pollfd> fds;
        int timeout = -1;
        pollRetiring(shared, fds, timeout);
        if (fds.empty()) break;
        if (poll(fds.data(), fds.size(), timeout) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        dispatchRetiring(shared, fds.data());
    }
    for (auto& closing : shared.retiring) closeHost(*closing.host);
    if (source.publish) publishWindows(shared, windows);
    return status != 0;
}
