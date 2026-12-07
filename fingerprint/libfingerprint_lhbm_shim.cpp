/*
 * Copyright (C) 2024 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "fingerprint_lhbm_shim"

#include <aidl/android/hardware/biometrics/common/ICancellationSignal.h>
#include <aidl/android/hardware/biometrics/fingerprint/ISession.h>
#include <aidl/android/hardware/biometrics/fingerprint/ISessionCallback.h>
#include <android-base/file.h>
#include <android/binder_ibinder.h>
#include <dlfcn.h>
#include <log/log.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>

namespace {

using ::aidl::android::hardware::biometrics::common::ICancellationSignal;
using ::aidl::android::hardware::biometrics::fingerprint::ISession;
using ::aidl::android::hardware::biometrics::fingerprint::ISessionCallback;

constexpr const char* kLhbmPath = "/sys/class/meizu/lcm/display/Lhbm";
constexpr const char* kLhbmStatePath = "/sys/class/meizu/lcm/display/Lhbm_state";
constexpr const char* kSessionDescriptor = "android.hardware.biometrics.fingerprint.ISession";
constexpr const char* kSessionCallbackDescriptor =
        "android.hardware.biometrics.fingerprint.ISessionCallback";
constexpr const char* kCancelDescriptor = "android.hardware.biometrics.common.ICancellationSignal";

std::atomic<bool> gLhbmActive{false};
AIBinder_Class_onTransact gOrigSessionOnTransact = nullptr;
AIBinder_Class_onTransact gOrigCancelOnTransact = nullptr;
AIBinder_Class* gSessionCallbackClass = nullptr;

bool writeLhbm(bool enable) {
    const char* value = enable ? "1\n" : "0\n";
    if (!android::base::WriteStringToFile(value, kLhbmPath)) {
        ALOGE("Failed to write %s to %s", enable ? "1" : "0", kLhbmPath);
        return false;
    }
    gLhbmActive.store(enable);
    return true;
}

void waitForLhbmReady() {
    for (int i = 0; i < 20; ++i) {
        std::string state;
        if (android::base::ReadFileToString(kLhbmStatePath, &state)) {
            if (state.find("11") != std::string::npos) {
                return;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void enableLhbm() {
    if (writeLhbm(true)) {
        waitForLhbmReady();
    }
}

void disableLhbmIfActive() {
    if (gLhbmActive.load()) {
        writeLhbm(false);
    }
}

binder_status_t wrappedSessionOnTransact(AIBinder* binder, transaction_code_t code,
                                         const AParcel* in, AParcel* out) {
    if (code == ISession::TRANSACTION_onPointerDown) {
        enableLhbm();
        return gOrigSessionOnTransact(binder, code, in, out);
    }

    binder_status_t status = gOrigSessionOnTransact(binder, code, in, out);

    if (code == ISession::TRANSACTION_onPointerUp || code == ISession::TRANSACTION_close) {
        disableLhbmIfActive();
    }
    return status;
}

binder_status_t wrappedCancelOnTransact(AIBinder* binder, transaction_code_t code,
                                        const AParcel* in, AParcel* out) {
    binder_status_t status = gOrigCancelOnTransact(binder, code, in, out);
    if (code == ICancellationSignal::TRANSACTION_cancel) {
        disableLhbmIfActive();
    }
    return status;
}

}  // namespace

// Work around Flyme gf_fingerprint.default.so's get_force_path(), which calls
// strncpy(dst, src, strlen(src)) without NUL-termination for "/dev/input" and "eventN".
extern "C" char* strncpy(char* dst, const char* src, size_t n) {
    using StrncpyFn = char* (*)(char*, const char*, size_t);
    static auto origStrncpy = reinterpret_cast<StrncpyFn>(dlsym(RTLD_NEXT, "strncpy"));
    char* ret = origStrncpy(dst, src, n);
    if (src != nullptr && ((n == 10 && std::memcmp(src, "/dev/input", 10) == 0) ||
                           (n >= 6 && n <= 8 && std::memcmp(src, "event", 5) == 0))) {
        dst[n] = '\0';
    }
    return ret;
}

extern "C" AIBinder_Class* AIBinder_Class_define(const char* interfaceDescriptor,
                                                 AIBinder_Class_onCreate onCreate,
                                                 AIBinder_Class_onDestroy onDestroy,
                                                 AIBinder_Class_onTransact onTransact) {
    using DefineFn = AIBinder_Class* (*)(const char*, AIBinder_Class_onCreate,
                                         AIBinder_Class_onDestroy, AIBinder_Class_onTransact);
    static auto origDefine = reinterpret_cast<DefineFn>(dlsym(RTLD_NEXT, "AIBinder_Class_define"));
    if (!origDefine) {
        ALOGE("Failed to resolve AIBinder_Class_define via RTLD_NEXT");
        return nullptr;
    }

    if (interfaceDescriptor != nullptr && onTransact != nullptr) {
        if (std::strcmp(interfaceDescriptor, kSessionDescriptor) == 0) {
            ALOGI("Hooking ISession transactions for Meizu LHBM");
            gOrigSessionOnTransact = onTransact;
            onTransact = wrappedSessionOnTransact;
        } else if (std::strcmp(interfaceDescriptor, kCancelDescriptor) == 0) {
            gOrigCancelOnTransact = onTransact;
            onTransact = wrappedCancelOnTransact;
        }
    }

    AIBinder_Class* cls = origDefine(interfaceDescriptor, onCreate, onDestroy, onTransact);
    if (interfaceDescriptor != nullptr &&
        std::strcmp(interfaceDescriptor, kSessionCallbackDescriptor) == 0) {
        gSessionCallbackClass = cls;
    }
    return cls;
}

extern "C" binder_status_t AIBinder_transact(AIBinder* binder, transaction_code_t code,
                                             AParcel** in, AParcel** out, binder_flags_t flags) {
    using TransactFn =
            binder_status_t (*)(AIBinder*, transaction_code_t, AParcel**, AParcel**, binder_flags_t);
    static auto origTransact = reinterpret_cast<TransactFn>(dlsym(RTLD_NEXT, "AIBinder_transact"));

    if (binder != nullptr && gSessionCallbackClass != nullptr &&
        AIBinder_getClass(binder) == gSessionCallbackClass) {
        if (code == ISessionCallback::TRANSACTION_onAuthenticationSucceeded ||
            code == ISessionCallback::TRANSACTION_onAuthenticationFailed ||
            code == ISessionCallback::TRANSACTION_onEnrollmentProgress ||
            code == ISessionCallback::TRANSACTION_onError) {
            disableLhbmIfActive();
        }
    }

    return origTransact(binder, code, in, out, flags);
}
