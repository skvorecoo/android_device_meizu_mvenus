/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "mvenus-goodix"

#include "Goodix.h"

#include <dlfcn.h>
#include <log/log.h>

#include <cerrno>

#define GOODIX_RESET_SYMBOL "_ZN6goodix15FingerprintCore12resetLockoutEPKv"

bool checkBinding(const void* module, const char* symbol, uintptr_t expected);

// Keep the declaration on the exported C++ symbol used by the stock wrapper.
extern "C" int goodixCoreResetLockout(void* core, const void* token) asm(GOODIX_RESET_SYMBOL);

namespace {
using ResetLockout = int (*)(void* core, const void* token);
ResetLockout gOriginalResetLockout = nullptr;

struct ResetRequest {
    const hw_auth_token_t& token;
    int result = -EIO;
};
thread_local ResetRequest* gResetRequest = nullptr;
}  // namespace

int goodixCoreResetLockout(void* core, const void* token) {
    if (!gOriginalResetLockout) return -ENODEV;
    if (!gResetRequest) return gOriginalResetLockout(core, token);
    gResetRequest->result = gOriginalResetLockout(core, &gResetRequest->token);
    return gResetRequest->result;
}

namespace mvenus {
bool setupResetLockout(const hw_module_t* module) {
    if (!checkBinding(module, GOODIX_RESET_SYMBOL,
                      reinterpret_cast<uintptr_t>(&goodixCoreResetLockout))) {
        ALOGW("Goodix module did not bind %s to service interposer", GOODIX_RESET_SYMBOL);
        return false;
    }
    void* handle = dlopen("libgf_hal.so", RTLD_NOW | RTLD_NOLOAD);
    if (!handle) {
        ALOGW("libgf_hal.so is not loaded: %s", dlerror());
        return false;
    }
    // dlsym on the libgf_hal handle finds its implementation rather than ours.
    auto real = reinterpret_cast<ResetLockout>(dlsym(handle, GOODIX_RESET_SYMBOL));
    dlclose(handle);
    if (!real || real == &goodixCoreResetLockout) {
        ALOGW("Failed to resolve original %s from libgf_hal.so", GOODIX_RESET_SYMBOL);
        return false;
    }
    gOriginalResetLockout = real;
    ALOGI("Bound Goodix resetLockout interposer (%p -> %p)", &goodixCoreResetLockout, real);
    return true;
}

int resetGoodixLockout(GoodixDevice* device, const hw_auth_token_t& token) {
    if (!gOriginalResetLockout) return -ENOTSUP;
    // Slot 0xe0 builds an uninitialized token and discards the core's status.
    // Supply the caller's actual HAT to the real TA-backed method and retain
    // its result. Other calls and other threads do not use this token.
    ResetRequest request{token};
    gResetRequest = &request;
    device->resetLockout(device);
    gResetRequest = nullptr;
    return request.result;
}
}  // namespace mvenus
