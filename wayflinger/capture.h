#pragma once
#include "layers.h"
#include <android/gui/CaptureArgs.h>
#include <gui/ScreenCaptureResults.h>

android::gui::ScreenCaptureResults captureSnapshot(
        Nodes nodes, extent display, const std::map<uint64_t, extent>& areas,
        const android::sp<android::IBinder>& handle, bool childrenOnly,
        const android::gui::CaptureArgs& args, extent output);
