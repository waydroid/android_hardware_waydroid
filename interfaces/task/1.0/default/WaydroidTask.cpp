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

#define LOG_TAG "WaydroidTask"

#include "WaydroidTask.h"

#include <thread>
#include <unistd.h>

#include <log/log.h>

#include <android/api-level.h>
#include <utils/String16.h>
#include <utils/String8.h>

namespace vendor {
namespace waydroid {
namespace task {
namespace V1_0 {
namespace implementation {

// Methods from ::vendor::waydroid::task::V1_0::IWaydroidTask follow.
Return<void> WaydroidTask::setFocusedTask(uint32_t taskID) {
    if (mActivityTaskManager == nullptr) {
        sp<IBinder> binderTask = android::defaultServiceManager()->getService(android::String16("activity_task"));
        if (binderTask != nullptr)
            mActivityTaskManager = android::interface_cast<IActivityTaskManager>(binderTask);
    }
    if (mActivityTaskManager != nullptr)
        mActivityTaskManager->setFocusedTask(taskID);
    return Void();
}

Return<void> WaydroidTask::removeTask(uint32_t taskID) {
    bool ret;
    if (mActivityTaskManager == nullptr) {
        sp<IBinder> binderTask = android::defaultServiceManager()->getService(android::String16("activity_task"));
        if (binderTask != nullptr)
            mActivityTaskManager = android::interface_cast<IActivityTaskManager>(binderTask);
    }
    if (mActivityTaskManager != nullptr)
        mActivityTaskManager->removeTask(taskID, &ret);
    return Void();
}

Return<void> WaydroidTask::removeAllVisibleRecentTasks() {
    if (mActivityTaskManager == nullptr) {
        sp<IBinder> binderTask = android::defaultServiceManager()->getService(android::String16("activity_task"));
        if (binderTask != nullptr)
            mActivityTaskManager = android::interface_cast<IActivityTaskManager>(binderTask);
    }
    if (mActivityTaskManager != nullptr)
        mActivityTaskManager->removeAllVisibleRecentTasks();
    return Void();
}

Return<void> WaydroidTask::getAppName(const hidl_string& packageName, getAppName_cb _hidl_cb) {
    android::String16 AppName;
    if (mPlatform == nullptr) {
        sp<IBinder> binderPlatform = android::defaultServiceManager()->getService(android::String16("waydroidplatform"));
        if (binderPlatform != nullptr)
            mPlatform = android::interface_cast<IPlatform>(binderPlatform);
    }
    if (mPlatform != nullptr)
        mPlatform->getAppName(android::String16(packageName.c_str()), &AppName);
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

// Methods from ::vendor::waydroid::task::V1_1::IWaydroidTask follow.
// The composer sends the first rate while Android boots, before system_server publishes
// waydroidplatform, and doesn't send it again, so a thread keeps the latest rate until it is set.
Return<void> WaydroidTask::setRefreshRate(uint32_t millihertz) {
    std::scoped_lock lock(mRefreshMutex);
    mRefreshRate = millihertz;
    startRefreshThreadLocked();
    return Void();
}

// 0 lifts the cap. The vote lives in system_server's memory, so the thread sends it again when
// system_server restarts.
Return<void> WaydroidTask::setRefreshRateCap(uint32_t millihertz) {
    std::scoped_lock lock(mRefreshMutex);
    mRefreshCap = millihertz;
    startRefreshThreadLocked();
    return Void();
}

void WaydroidTask::startRefreshThreadLocked() {
    mRefreshChanged.notify_one();
    if (!mRefreshThreadStarted) {
        mRefreshThreadStarted = true;
        std::thread(&WaydroidTask::applyRefreshRates, this).detach();
    }
}

void WaydroidTask::PlatformDeath::binderDied(const ::android::wp<IBinder> &) {
    std::scoped_lock lock(mTask->mRefreshMutex);
    mTask->mPlatformDied = true;
    mTask->mRefreshChanged.notify_one();
}

void WaydroidTask::applyRefreshRates() {
    constexpr int32_t kSettingsSystem = 1;
    constexpr int64_t kUnknown = -1;
    sp<IPlatform> platform;
    // getService hands back the same proxy while system_server lives; link it to mPlatformDeath once
    sp<IBinder> linked;
    uint32_t applied = 0;
    // Unknown at first, so the composer's first cap goes out even when it is 0
    int64_t appliedCap = kUnknown;
    for (;;) {
        uint32_t millihertz;
        uint32_t cap;
        bool sendCap;
        {
            std::unique_lock lock(mRefreshMutex);
            mRefreshChanged.wait(lock, [&] {
                return mPlatformDied || mRefreshRate != applied ||
                        (mCapSupported && mRefreshCap != appliedCap);
            });
            if (mPlatformDied) {
                mPlatformDied = false;
                platform = nullptr;
                linked = nullptr;
                appliedCap = kUnknown;
            }
            millihertz = mRefreshRate;
            cap = mRefreshCap;
            sendCap = mCapSupported && cap != appliedCap;
        }
        if (platform == nullptr) {
            sp<IBinder> binderPlatform = android::defaultServiceManager()->getService(android::String16("waydroidplatform"));
            if (binderPlatform == nullptr) {
                sleep(1);
                continue;
            }
            if (binderPlatform != linked) {
                if (linked != nullptr)
                    linked->unlinkToDeath(mPlatformDeath);
                linked = nullptr;
                if (binderPlatform->linkToDeath(mPlatformDeath) != ::android::OK) {
                    // It died between getService and here
                    sleep(1);
                    continue;
                }
                linked = binderPlatform;
            }
            platform = android::interface_cast<IPlatform>(binderPlatform);
        }
        bool failed = false;
        if (millihertz != applied) {
            android::String16 rate(android::String8::format("%u.%03u", millihertz / 1000, millihertz % 1000));
            // Lowering the minimum first keeps the range valid whichever way the rate moves
            if (platform->settingsPutString(kSettingsSystem, android::String16("min_refresh_rate"), android::String16("0")).isOk() &&
                platform->settingsPutString(kSettingsSystem, android::String16("peak_refresh_rate"), rate).isOk() &&
                platform->settingsPutString(kSettingsSystem, android::String16("min_refresh_rate"), rate).isOk()) {
                applied = millihertz;
            } else {
                failed = true;
            }
        }
        if (!failed && sendCap) {
            ::android::binder::Status status = platform->setRefreshRateCap(cap / 1000.0f, mCapToken);
            if (status.isOk()) {
                appliedCap = cap;
            } else if (status.exceptionCode() == ::android::binder::Status::EX_TRANSACTION_FAILED &&
                       status.transactionError() == ::android::UNKNOWN_TRANSACTION) {
                // A system image from before IPlatform.setRefreshRateCap
                ALOGW("waydroidplatform has no setRefreshRateCap; Android keeps its rate while hidden");
                std::scoped_lock lock(mRefreshMutex);
                mCapSupported = false;
            } else if (status.exceptionCode() != ::android::binder::Status::EX_TRANSACTION_FAILED) {
                // A refusal, not a dead system_server: another try gets the same answer
                ALOGE("waydroidplatform refused setRefreshRateCap: %s", status.toString8().c_str());
                std::scoped_lock lock(mRefreshMutex);
                mCapSupported = false;
            } else {
                failed = true;
            }
        }
        if (failed) {
            // system_server restarted, or isn't ready yet
            platform = nullptr;
            sleep(1);
        }
    }
}

}  // namespace implementation
}  // namespace V1_0
}  // namespace task
}  // namespace waydroid
}  // namespace vendor
