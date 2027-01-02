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

#pragma once

#include <condition_variable>
#include <mutex>

#include <binder/Binder.h>
#include <binder/IBinder.h>
#include <binder/IServiceManager.h>
#include <vendor/waydroid/task/1.1/IWaydroidTask.h>
#include <hidl/MQDescriptor.h>
#include <hidl/Status.h>

#include <android/app/IActivityTaskManager.h>
#include <lineageos/waydroid/IPlatform.h>

namespace vendor {
namespace waydroid {
namespace task {
namespace V1_0 {
namespace implementation {

using ::android::hardware::hidl_array;
using ::android::hardware::hidl_memory;
using ::android::hardware::hidl_string;
using ::android::hardware::hidl_vec;
using ::android::hardware::Return;
using ::android::hardware::Void;
using ::android::sp;
using ::android::IBinder;

using ::android::app::IActivityTaskManager;
using ::lineageos::waydroid::IPlatform;

struct WaydroidTask : public ::vendor::waydroid::task::V1_1::IWaydroidTask {
    // Methods from ::vendor::waydroid::task::V1_0::IWaydroidTask follow.
    Return<void> setFocusedTask(uint32_t taskID) override;
    Return<void> removeTask(uint32_t taskID) override;
    Return<void> removeAllVisibleRecentTasks() override;
    Return<void> getAppName(const hidl_string& packageName, getAppName_cb _hidl_cb) override;
    // Methods from ::vendor::waydroid::task::V1_1::IWaydroidTask follow.
    Return<void> setRefreshRate(uint32_t millihertz) override;
    Return<void> setRefreshRateCap(uint32_t millihertz) override;
  private:
    struct PlatformDeath : public IBinder::DeathRecipient {
        explicit PlatformDeath(WaydroidTask *task) : mTask(task) {}
        void binderDied(const ::android::wp<IBinder> &) override;
        WaydroidTask *mTask;
    };

    void applyRefreshRates();
    void startRefreshThreadLocked();

    sp<IActivityTaskManager> mActivityTaskManager;
    sp<IPlatform> mPlatform;

    std::mutex mRefreshMutex;
    std::condition_variable mRefreshChanged;
    uint32_t mRefreshRate = 0;
    uint32_t mRefreshCap = 0;
    // A system image without IPlatform.setRefreshRateCap: caps stop, rates go on
    bool mCapSupported = true;
    // system_server died: the cap vote died with it, so the thread sends it again
    bool mPlatformDied = false;
    bool mRefreshThreadStarted = false;
    // waydroidplatform ties the cap vote to this binder, so the vote ends if this process dies
    sp<IBinder> mCapToken = sp<::android::BBinder>::make();
    sp<PlatformDeath> mPlatformDeath = sp<PlatformDeath>::make(this);
};

}  // namespace implementation
}  // namespace V1_0
}  // namespace task
}  // namespace waydroid
}  // namespace vendor
