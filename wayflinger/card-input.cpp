#include "card-input.h"
#include <android/input.h>
#include <android/log.h>
#include <binder/IServiceManager.h>
#include <binder/Parcel.h>
#include <utils/Timers.h>

using namespace android;

namespace {

// Same private InputFlinger interface as the Waydroid task HAL.
constexpr uint32_t InjectTaskTouch = 0x57440001;
constexpr uint32_t SetKeyTarget = 0x57440003;
constexpr uint32_t InjectTaskMouse = 0x57440004;
// Private ActivityTaskManager calls.
constexpr uint32_t DropOnApp = 0x57440005;
constexpr uint32_t CancelDrag = 0x57440006;

bool sendInput(uint32_t code, const Parcel& data) {
    static sp<IBinder> service;
    if (!service) service = defaultServiceManager()->checkService(String16("inputflinger"));
    if (!service) return false;
    Parcel reply;
    auto status = service->transact(code, data, &reply);
    if (status == DEAD_OBJECT) service.clear();
    int32_t result = 0;
    if (status == OK && code != SetKeyTarget) status = reply.readInt32(&result);
    if (status == OK && !result) return true;
    __android_log_print(ANDROID_LOG_WARN, "Wayflinger", "input %x failed %d result %d",
                        code, status, result);
    return false;
}

bool keyTarget(void* data, bool focused) {
    // A previous connection's leave can arrive after a key in the new one.
    static CardInput* current = nullptr;
    auto& input = *static_cast<CardInput*>(data);
    if (focused && !input.application) return false;
    if (!focused && current != &input) return true;
    Parcel request;
    request.writeInterfaceToken(String16("android.os.IInputFlinger"));
    request.writeStrongBinder(focused ? input.application : nullptr);
    bool sent = sendInput(SetKeyTarget, request);
    if (!focused || sent) current = focused ? &input : nullptr;
    return sent;
}

bool mouse(void* data, const mouse_event* event) {
    // The next window's enter can come before the last one's leave.
    static CardInput* current = nullptr;
    auto& input = *static_cast<CardInput*>(data);
    const auto& e = *event;
    if (e.action == MOUSE_EXIT && current != &input) return true;
    const bool first = e.action == MOUSE_PRESS && e.buttons == e.button;
    if (first) {
        input.pressed = input.application;
        input.pressTime = systemTime(SYSTEM_TIME_MONOTONIC);
    }
    const bool held = e.action == MOUSE_PRESS || e.action == MOUSE_DRAG ||
            e.action == MOUSE_RELEASE || e.action == MOUSE_CANCEL;
    const auto target = held ? input.pressed : input.application;
    if (!target) return false;
    auto send = [&](int action, uint32_t button = 0) {
        Parcel request;
        request.writeInterfaceToken(String16("android.os.IInputFlinger"));
        request.writeStrongBinder(target);
        request.writeInt32(action);
        request.writeInt32(button);
        request.writeInt32(e.buttons);
        request.writeInt32(e.meta);
        request.writeInt64(held ? input.pressTime : 0);
        for (float value : {float(e.x), float(e.y), e.horizontal, e.vertical})
            request.writeFloat(value);
        return sendInput(InjectTaskMouse, request);
    };
    current = e.action == MOUSE_EXIT ? nullptr : &input;
    switch (e.action) {
    case MOUSE_HOVER:
        return send(AMOTION_EVENT_ACTION_HOVER_MOVE);
    case MOUSE_EXIT:
        return send(AMOTION_EVENT_ACTION_HOVER_EXIT);
    case MOUSE_SCROLL:
        return send(AMOTION_EVENT_ACTION_SCROLL);
    case MOUSE_DRAG:
        return send(AMOTION_EVENT_ACTION_MOVE);
    case MOUSE_PRESS:
        // Same order as Android's own mouse driver.
        if (!send(first ? AMOTION_EVENT_ACTION_DOWN : AMOTION_EVENT_ACTION_MOVE)) {
            if (first) input.pressed.clear();
            return false;
        }
        send(AMOTION_EVENT_ACTION_BUTTON_PRESS, e.button);
        return true;
    case MOUSE_RELEASE:
        send(AMOTION_EVENT_ACTION_BUTTON_RELEASE, e.button);
        if (e.buttons) return send(AMOTION_EVENT_ACTION_MOVE);
        send(AMOTION_EVENT_ACTION_UP);
        input.pressed.clear();
        return true;
    case MOUSE_CANCEL:
        send(AMOTION_EVENT_ACTION_CANCEL);
        input.pressed.clear();
        return true;
    }
    return false;
}

bool touch(void* data, seat_action action, int index, const seat_point* points, int count) {
    auto& input = *static_cast<CardInput*>(data);
    const int64_t now = systemTime(SYSTEM_TIME_MONOTONIC);
    const int pointer = index << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    int motion = AMOTION_EVENT_ACTION_MOVE;
    if (action == SEAT_DOWN) {
        if (count == 1) {
            input.gesture = input.application;
            input.downTime = now;
            motion = AMOTION_EVENT_ACTION_DOWN;
        } else {
            motion = AMOTION_EVENT_ACTION_POINTER_DOWN | pointer;
        }
    } else if (action == SEAT_UP) {
        motion = count == 1 ? AMOTION_EVENT_ACTION_UP : AMOTION_EVENT_ACTION_POINTER_UP | pointer;
    } else if (action == SEAT_CANCEL) {
        motion = AMOTION_EVENT_ACTION_CANCEL;
    }
    if (!input.gesture) return false;
    Parcel request;
    request.writeInterfaceToken(String16("android.os.IInputFlinger"));
    request.writeStrongBinder(input.gesture);
    request.writeInt32(motion);
    request.writeInt64(input.downTime);
    request.writeInt64(now);
    request.writeInt32(count);
    for (int i = 0; i < count; ++i) {
        request.writeInt32(points[i].id);
        request.writeFloat(points[i].x);
        request.writeFloat(points[i].y);
        request.writeFloat(action == SEAT_UP && i == index ? 0.f : 1.f);
    }
    bool sent = sendInput(InjectTaskTouch, request);
    if (action == SEAT_CANCEL || (count == 1 && (action == SEAT_UP || !sent)))
        input.gesture.clear();
    return sent;
}

}  // namespace

void CardInput::enable() {
    target.data = this;
    target.touch = touch;
    target.key_target = keyTarget;
    target.mouse = mouse;
}

// One-way: WindowManager may be waiting for this process.
static void tellActivityManager(uint32_t code, const Parcel& data) {
    auto service = defaultServiceManager()->checkService(String16("activity_task"));
    if (!service || service->transact(code, data, nullptr, IBinder::FLAG_ONEWAY) != OK)
        __android_log_print(ANDROID_LOG_WARN, "Wayflinger", "drag call %x failed", code);
}

void dropOnApp(const sp<IBinder>& activity, int x, int y, const clipboard::Clip& clip) {
    Parcel data;
    data.writeInterfaceToken(String16("android.app.IActivityTaskManager"));
    data.writeStrongBinder(activity);
    data.writeFloat(x);
    data.writeFloat(y);
    data.writeInt32(clip.size());
    for (const auto& format : clip) {
        data.writeString16(String16(format.mime.c_str()));
        int fd = clipboard::writeFile(*format.data);
        if (fd < 0 || data.writeFileDescriptor(fd, true) != OK) return;
    }
    tellActivityManager(DropOnApp, data);
}

void cancelAndroidDrag() {
    Parcel data;
    data.writeInterfaceToken(String16("android.app.IActivityTaskManager"));
    tellActivityManager(CancelDrag, data);
}
