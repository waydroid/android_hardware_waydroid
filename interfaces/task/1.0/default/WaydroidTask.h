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

#include <binder/IBinder.h>
#include <binder/IServiceManager.h>
#include <vendor/waydroid/task/1.1/IWaydroidTask.h>
#include <hidl/MQDescriptor.h>
#include <hidl/Status.h>

#include <mutex>
#include <unordered_map>
#include <unordered_set>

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

using TouchPoint = ::vendor::waydroid::task::V1_1::IWaydroidTask::TouchPoint;

struct WaydroidTask : public ::vendor::waydroid::task::V1_1::IWaydroidTask {
    // Methods from ::vendor::waydroid::task::V1_0::IWaydroidTask follow.
    Return<void> setFocusedTask(uint32_t taskID) override;
    Return<void> removeTask(uint32_t taskID) override;
    Return<void> removeAllVisibleRecentTasks() override;
    Return<void> getAppName(const hidl_string& packageName, getAppName_cb _hidl_cb) override;
    // Methods from ::vendor::waydroid::task::V1_1::IWaydroidTask follow.
    Return<bool> injectTaskTouch(uint32_t taskID, int32_t action, int64_t downTime,
                                 int64_t eventTime, const hidl_vec<TouchPoint>& pointers) override;
    Return<void> setKeyTarget(uint32_t taskID) override;
    Return<bool> setTaskHidden(uint32_t taskID, bool hidden) override;
    Return<bool> setTaskSize(uint32_t taskID, int32_t width, int32_t height) override;
  private:
    sp<IActivityTaskManager> getActivityTaskManager();
    sp<IPlatform> getPlatform();

    sp<IActivityTaskManager> mActivityTaskManager;
    sp<IPlatform> mPlatform;

    sp<IBinder> getService(sp<IBinder>& cache, const char* name);
    sp<IBinder> taskInputToken(uint32_t taskID);
    std::mutex mInputMutex;
    sp<IBinder> mActivityTaskBinder;
    sp<IBinder> mInputFlinger;
    // Application token per task, refreshed on each gesture's first touch.
    std::unordered_map<uint32_t, sp<IBinder>> mInputTokens;
    std::unordered_set<uint32_t> mLoggedTasks;
    uint32_t mKeyTask = 0;
    sp<IBinder> mKeyToken;
};

}  // namespace implementation
}  // namespace V1_0
}  // namespace task
}  // namespace waydroid
}  // namespace vendor
