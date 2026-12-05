/*
 * Copyright (C) 2021 The Waydroid Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "WaydroidTask.h"

#include <android/api-level.h>
#include <log/log.h>
#include <utils/String16.h>
#include <utils/String8.h>

#include <binder/Parcel.h>

namespace vendor {
namespace waydroid {
namespace task {
namespace V1_0 {
namespace implementation {

/* This service outlives system_server (framework soft-reboots restart
 * system_server but not vendor HALs), so a cached proxy can point at a dead
 * binder and every call silently vanishes. Re-resolve when that happens. */
sp<IActivityTaskManager> WaydroidTask::getActivityTaskManager() {
    if (mActivityTaskManager != nullptr
        && !::android::IInterface::asBinder(mActivityTaskManager)->isBinderAlive()) {
        ALOGW("activity_task binder died (system_server restart?), re-resolving");
        mActivityTaskManager = nullptr;
    }
    if (mActivityTaskManager == nullptr) {
        sp<IBinder> binderTask = android::defaultServiceManager()->getService(android::String16("activity_task"));
        if (binderTask != nullptr)
            mActivityTaskManager = android::interface_cast<IActivityTaskManager>(binderTask);
    }
    return mActivityTaskManager;
}

sp<IPlatform> WaydroidTask::getPlatform() {
    if (mPlatform != nullptr
        && !::android::IInterface::asBinder(mPlatform)->isBinderAlive()) {
        ALOGW("waydroidplatform binder died (system_server restart?), re-resolving");
        mPlatform = nullptr;
    }
    if (mPlatform == nullptr) {
        sp<IBinder> binderPlatform = android::defaultServiceManager()->getService(android::String16("waydroidplatform"));
        if (binderPlatform != nullptr)
            mPlatform = android::interface_cast<IPlatform>(binderPlatform);
    }
    return mPlatform;
}

// Methods from ::vendor::waydroid::task::V1_0::IWaydroidTask follow.
Return<void> WaydroidTask::setFocusedTask(uint32_t taskID) {
    sp<IActivityTaskManager> atm = getActivityTaskManager();
    if (atm != nullptr) {
        auto status = atm->setFocusedTask(taskID);
        if (!status.isOk())
            ALOGE("setFocusedTask(%u) failed: %s", taskID, status.toString8().c_str());
    } else {
        ALOGE("setFocusedTask(%u): activity_task service unavailable", taskID);
    }
    return Void();
}

sp<IBinder> WaydroidTask::getService(sp<IBinder>& cache, const char* name) {
    if (cache != nullptr && !cache->isBinderAlive()) cache = nullptr;
    if (cache == nullptr)
        cache = android::defaultServiceManager()->checkService(android::String16(name));
    return cache;
}

/* Private transactions, see ActivityTaskManagerService.onTransact in
 * frameworks/base and InputManager::onTransact in frameworks/native. */
static constexpr uint32_t kInjectTaskTouch = 0x57440001;
static constexpr uint32_t kGetTaskInputToken = 0x57440002;
static constexpr uint32_t kSetKeyTarget = 0x57440003;
static constexpr int32_t kActionMask = 0xff; /* AMOTION_EVENT_ACTION_MASK */
static constexpr int32_t kActionDown = 0;    /* AMOTION_EVENT_ACTION_DOWN */

sp<IBinder> WaydroidTask::taskInputToken(uint32_t taskID) {
    sp<IBinder> token;
    sp<IBinder> atm = getService(mActivityTaskBinder, "activity_task");
    android::Parcel data, reply;
    data.writeInterfaceToken(android::String16("android.app.IActivityTaskManager"));
    data.writeInt32(static_cast<int32_t>(taskID));
    if (atm != nullptr && atm->transact(kGetTaskInputToken, data, &reply) == android::OK)
        reply.readNullableStrongBinder(&token);
    return token;
}

Return<void> WaydroidTask::setKeyTarget(uint32_t taskID) {
    std::scoped_lock lock(mInputMutex);
    sp<IBinder> input = getService(mInputFlinger, "inputflinger");
    if (input == nullptr)
        return Void();
    /* Resolved per call: the card's top activity changes under the host's
     * keyboard focus. Unknown tasks fall back to Android's focus. */
    sp<IBinder> token = taskID ? taskInputToken(taskID) : nullptr;
    if (taskID != mKeyTask || (token == nullptr) != (mKeyToken == nullptr) || token != mKeyToken)
        ALOGI("keys go to task %u (%s)", taskID,
              token != nullptr ? "its window" : "no window, Android's focus");
    mKeyTask = taskID;
    mKeyToken = token;
    android::Parcel data, reply;
    data.writeInterfaceToken(android::String16("android.os.IInputFlinger"));
    data.writeStrongBinder(token);
    input->transact(kSetKeyTarget, data, &reply);
    return Void();
}

Return<bool> WaydroidTask::injectTaskTouch(uint32_t taskID, int32_t action, int64_t downTime,
                                           int64_t eventTime,
                                           const hidl_vec<TouchPoint>& pointers) {
    std::scoped_lock lock(mInputMutex);
    sp<IBinder> input = getService(mInputFlinger, "inputflinger");
    if (input == nullptr || pointers.size() == 0)
        return false;

    /* The token changes when another activity comes on top; a gesture
     * stays with the window it started on. */
    sp<IBinder>& token = mInputTokens[taskID];
    if ((action & kActionMask) == kActionDown)
        token = taskInputToken(taskID);
    if (token == nullptr) {
        if ((action & kActionMask) == kActionDown)
            ALOGW("task %u: no input token, using the shared touchscreen", taskID);
        return false;
    }

    android::Parcel data, reply;
    data.writeInterfaceToken(android::String16("android.os.IInputFlinger"));
    data.writeStrongBinder(token);
    data.writeInt32(action);
    data.writeInt64(downTime);
    data.writeInt64(eventTime);
    data.writeInt32(static_cast<int32_t>(pointers.size()));
    for (const auto& p : pointers) {
        data.writeInt32(p.id);
        data.writeFloat(p.x);
        data.writeFloat(p.y);
        data.writeFloat(p.pressure);
    }
    int32_t result = -1;
    if (input->transact(kInjectTaskTouch, data, &reply) != android::OK ||
        reply.readInt32(&result) != android::OK)
        return false;
    if ((action & kActionMask) == kActionDown && result != 0)
        ALOGW("task %u: touch refused (%d), using the shared touchscreen", taskID, result);
    else if ((action & kActionMask) == kActionDown && mLoggedTasks.insert(taskID).second)
        ALOGI("task %u: touch goes straight to its window", taskID);
    /* InputEventInjectionResult::SUCCEEDED */
    return result == 0;
}

Return<bool> WaydroidTask::setTaskHidden(uint32_t taskID, bool hidden) {
    sp<IPlatform> platform = getPlatform();
    bool applied = false;
    if (platform == nullptr) {
        ALOGE("setTaskHidden(%u): waydroidplatform service unavailable", taskID);
        return false;
    }
    auto status = platform->setTaskHidden(taskID, hidden, &applied);
    if (!status.isOk()) {
        ALOGE("setTaskHidden(%u, %d) failed: %s", taskID, hidden, status.toString8().c_str());
        return false;
    }
    return applied;
}

Return<bool> WaydroidTask::setTaskSize(uint32_t taskID, int32_t width, int32_t height) {
    sp<IPlatform> platform = getPlatform();
    bool applied = false;
    if (platform == nullptr) {
        ALOGE("setTaskSize(%u): waydroidplatform service unavailable", taskID);
        return false;
    }
    auto status = platform->setTaskSize(taskID, width, height, &applied);
    if (!status.isOk()) {
        ALOGE("setTaskSize(%u, %dx%d) failed: %s", taskID, width, height,
              status.toString8().c_str());
        return false;
    }
    return applied;
}

Return<void> WaydroidTask::removeTask(uint32_t taskID) {
    {
        std::scoped_lock lock(mInputMutex);
        mInputTokens.erase(taskID);
    }

    bool ret = false;
    sp<IActivityTaskManager> atm = getActivityTaskManager();
    if (atm != nullptr) {
        auto status = atm->removeTask(taskID, &ret);
        if (!status.isOk())
            ALOGE("removeTask(%u) failed: %s", taskID, status.toString8().c_str());
        else if (!ret)
            ALOGW("removeTask(%u): refused by ActivityTaskManager", taskID);
    } else {
        ALOGE("removeTask(%u): activity_task service unavailable", taskID);
    }
    return Void();
}

Return<void> WaydroidTask::removeAllVisibleRecentTasks() {
    sp<IActivityTaskManager> atm = getActivityTaskManager();
    if (atm != nullptr)
        atm->removeAllVisibleRecentTasks();
    return Void();
}

Return<void> WaydroidTask::getAppName(const hidl_string& packageName, getAppName_cb _hidl_cb) {
    android::String16 AppName;
    sp<IPlatform> platform = getPlatform();
    if (platform != nullptr)
        platform->getAppName(android::String16(packageName.c_str()), &AppName);
    android::String8 AppName8(AppName);
#if __ANDROID_API__ >= 34
    const char* OutAppName = AppName8.c_str();
#else
    const char* OutAppName = AppName8.string();
#endif
    if (strlen(OutAppName) == 0)
        OutAppName = packageName.c_str();
    _hidl_cb(OutAppName);
    return Void();
}

}  // namespace implementation
}  // namespace V1_0
}  // namespace task
}  // namespace waydroid
}  // namespace vendor
