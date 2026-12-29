#pragma once

#include "clipboard.h"
#include <binder/IBinder.h>
extern "C" {
#include "seat.h"
}

struct CardInput {
    seat_target target{}; // first: the surface's user data
    void* window = nullptr;
    android::sp<android::IBinder> application;
    android::sp<android::IBinder> gesture;
    int64_t downTime = 0;
    android::sp<android::IBinder> pressed;
    int64_t pressTime = 0;

    void enable();
};

// Position in Android's display. WindowManager finds the window under it.
void dropOnApp(const android::sp<android::IBinder>& activity, int x, int y, const clipboard::Clip&);
void cancelAndroidDrag();
