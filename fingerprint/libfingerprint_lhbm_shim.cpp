/*
 * Copyright (C) 2024 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "fingerprint_lhbm_shim"

#include <aidl/android/hardware/biometrics/common/ICancellationSignal.h>
#include <aidl/android/hardware/biometrics/fingerprint/AcquiredInfo.h>
#include <aidl/android/hardware/biometrics/fingerprint/ISession.h>
#include <aidl/android/hardware/biometrics/fingerprint/ISessionCallback.h>
#include <android-base/file.h>
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <dlfcn.h>
#include <log/log.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace {

using ::aidl::android::hardware::biometrics::common::ICancellationSignal;
using ::aidl::android::hardware::biometrics::fingerprint::AcquiredInfo;
using ::aidl::android::hardware::biometrics::fingerprint::ISession;
using ::aidl::android::hardware::biometrics::fingerprint::ISessionCallback;

constexpr const char* kLhbmPath = "/sys/class/meizu/lcm/display/Lhbm";
constexpr const char* kLhbmStatePath = "/sys/class/meizu/lcm/display/Lhbm_state";
constexpr const char* kSessionDescriptor = "android.hardware.biometrics.fingerprint.ISession";
constexpr const char* kSessionCallbackDescriptor =
        "android.hardware.biometrics.fingerprint.ISessionCallback";
constexpr const char* kCancelDescriptor = "android.hardware.biometrics.common.ICancellationSignal";

// Goodix Flyme vendor acquired codes sent on ISessionCallback::onAcquired(VENDOR, code).
constexpr int32_t kGoodixVendorCaptureStart = 2;
constexpr int64_t kAodEarlyUpGuardMs = 500;
constexpr int64_t kAodSafetyTimeoutMs = 600;

std::mutex gLhbmMutex;
bool gLhbmActive = false;
bool gIsAodSession = false;
bool gCaptureFinished = false;
uint64_t gLhbmGeneration = 0;
int64_t gLhbmEnableTimeMs = 0;

AIBinder_Class_onTransact gOrigSessionOnTransact = nullptr;
AIBinder_Class_onTransact gOrigCancelOnTransact = nullptr;
AIBinder_Class* gSessionCallbackClass = nullptr;

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

bool writeLhbmLocked(bool enable) {
    const char* value = enable ? "1\n" : "0\n";
    if (!android::base::WriteStringToFile(value, kLhbmPath)) {
        ALOGE("Failed to write %s to %s", enable ? "1" : "0", kLhbmPath);
        return false;
    }
    gLhbmActive = enable;
    if (!enable) {
        gIsAodSession = false;
        gCaptureFinished = false;
    }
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

bool isAodPointerDown(const AParcel* in) {
    if (in == nullptr) {
        return false;
    }
    int32_t savedPos = AParcel_getDataPosition(in);
    int32_t pointerId = 0;
    binder_status_t st = AParcel_readInt32(in, &pointerId);
    AParcel_setDataPosition(in, savedPos);
    // SystemUI UdfpsController::onAodInterrupt passes MotionEvent.INVALID_POINTER_ID (-1).
    return (st == STATUS_OK && pointerId == -1);
}

void enableLhbm(bool isAod) {
    bool written = false;
    {
        std::lock_guard<std::mutex> lock(gLhbmMutex);
        gLhbmGeneration++;
        gLhbmEnableTimeMs = nowMs();
        gIsAodSession = isAod;
        gCaptureFinished = false;
        written = writeLhbmLocked(true);
    }
    if (written) {
        waitForLhbmReady();
    }
}

void disableLhbmIfActive() {
    std::lock_guard<std::mutex> lock(gLhbmMutex);
    if (gLhbmActive) {
        writeLhbmLocked(false);
    }
}

void handlePointerUp() {
    uint64_t timerGen = 0;
    int64_t remainingMs = 0;
    {
        std::lock_guard<std::mutex> lock(gLhbmMutex);
        if (!gLhbmActive) {
            return;
        }
        int64_t elapsed = nowMs() - gLhbmEnableTimeMs;
        // Normal screen-on touches (pointerId >= 0) or completed captures turn off LHBM
        // immediately. For screen-off AOD interrupts that get a premature onPointerUp
        // before capture finishes, keep LHBM lit until capture/auth completes or timeout.
        if (!gIsAodSession || gCaptureFinished || elapsed >= kAodEarlyUpGuardMs) {
            writeLhbmLocked(false);
            return;
        }
        timerGen = gLhbmGeneration;
        remainingMs = kAodSafetyTimeoutMs - elapsed;
        if (remainingMs < 100) {
            remainingMs = 100;
        }
    }

    std::thread([timerGen, remainingMs]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(remainingMs));
        std::lock_guard<std::mutex> lock(gLhbmMutex);
        if (gLhbmActive && gLhbmGeneration == timerGen) {
            writeLhbmLocked(false);
        }
    }).detach();
}

void processOutgoingOnAcquired(AParcel* parcel) {
    if (parcel == nullptr) {
        return;
    }
    // BpSessionCallback::onAcquired serializes (int8_t info, int32_t vendorCode)
    // as two 4-byte Parcel words right at the end of the outgoing parcel.
    constexpr int32_t kPayloadBytes = 8;
    int32_t endPos = AParcel_getDataPosition(parcel);
    if (endPos < kPayloadBytes) {
        return;
    }
    int32_t payloadPos = endPos - kPayloadBytes;
    if (AParcel_setDataPosition(parcel, payloadPos) != STATUS_OK) {
        return;
    }

    int8_t rawInfo = 0;
    int32_t vendorCode = 0;
    if (AParcel_readByte(parcel, &rawInfo) != STATUS_OK ||
        AParcel_readInt32(parcel, &vendorCode) != STATUS_OK) {
        AParcel_setDataPosition(parcel, endPos);
        return;
    }

    auto info = static_cast<AcquiredInfo>(rawInfo);
    if (info == AcquiredInfo::VENDOR && vendorCode == kGoodixVendorCaptureStart) {
        // Goodix sends (VENDOR, 2) ~15ms after onPointerDown when capture starts.
        // AOSP treats VENDOR as capture-complete and immediately disables UDFPS display
        // mode + calls tryAodSendFingerUp(). Remap it to standard AcquiredInfo::START.
        if (AParcel_setDataPosition(parcel, payloadPos) == STATUS_OK) {
            AParcel_writeByte(parcel, static_cast<int8_t>(AcquiredInfo::START));
            AParcel_writeInt32(parcel, 0);
        }
        AParcel_setDataPosition(parcel, endPos);
        return;
    }

    AParcel_setDataPosition(parcel, endPos);

    if (info == AcquiredInfo::GOOD || info == AcquiredInfo::PARTIAL ||
        info == AcquiredInfo::INSUFFICIENT || info == AcquiredInfo::SENSOR_DIRTY ||
        info == AcquiredInfo::TOO_SLOW || info == AcquiredInfo::TOO_FAST ||
        info == AcquiredInfo::IMMOBILE || info == AcquiredInfo::TOO_BRIGHT) {
        std::lock_guard<std::mutex> lock(gLhbmMutex);
        gCaptureFinished = true;
    }
}

binder_status_t wrappedSessionOnTransact(AIBinder* binder, transaction_code_t code,
                                         const AParcel* in, AParcel* out) {
    if (code == ISession::TRANSACTION_onPointerDown) {
        bool isAod = isAodPointerDown(in);
        enableLhbm(isAod);
        return gOrigSessionOnTransact(binder, code, in, out);
    }

    binder_status_t status = gOrigSessionOnTransact(binder, code, in, out);

    if (code == ISession::TRANSACTION_close) {
        disableLhbmIfActive();
    } else if (code == ISession::TRANSACTION_onPointerUp) {
        handlePointerUp();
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
        if (code == ISessionCallback::TRANSACTION_onAcquired && in != nullptr) {
            processOutgoingOnAcquired(*in);
        } else if (code == ISessionCallback::TRANSACTION_onAuthenticationSucceeded ||
                   code == ISessionCallback::TRANSACTION_onAuthenticationFailed ||
                   code == ISessionCallback::TRANSACTION_onEnrollmentProgress ||
                   code == ISessionCallback::TRANSACTION_onError) {
            disableLhbmIfActive();
        }
    }

    return origTransact(binder, code, in, out, flags);
}
