/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "mvenus-goodix"

#include "Session.h"

#include <aidl/android/hardware/biometrics/common/ComponentInfo.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <dlfcn.h>
#include <hardware/hardware.h>
#include <log/log.h>

#include <cstring>
#include <mutex>
#include <string>

bool checkForcePathBinding(const void* module);

namespace {
using namespace aidl::android::hardware::biometrics::fingerprint;
using aidl::android::hardware::biometrics::common::SensorStrength;
using mvenus::GoodixDevice;
using mvenus::Session;
using ndk::ScopedAStatus;

constexpr char kModuleId[] = "gf_fingerprint";

class Fingerprint final : public BnFingerprint {
  public:
    explicit Fingerprint(GoodixDevice* device) : mDevice(device) {}

    ScopedAStatus getSensorProps(std::vector<SensorProps>* out) override {
        SensorProps props;
        props.commonProps.sensorId = 0;
        props.commonProps.sensorStrength = SensorStrength::STRONG;
        props.commonProps.maxEnrollmentsPerUser = mvenus::kMaxEnrollments;
        props.commonProps.componentInfo = {
                {"fingerprintSensor", "goodix/gw9558", "1.0", "", ""},
                {"matchingAlgorithm", "", "", "", "goodix/1.0"},
        };
        props.sensorType = FingerprintSensorType::UNDER_DISPLAY_OPTICAL;
        props.supportsNavigationGestures = false;
        props.supportsDetectInteraction = false;
        props.halHandlesDisplayTouches = false;
        props.halControlsIllumination = true;
        SensorLocation location;
        location.sensorLocationX = 632;
        location.sensorLocationY = 2460;
        location.sensorRadius = 116;
        props.sensorLocations = {location};
        *out = {props};
        return ScopedAStatus::ok();
    }

    ScopedAStatus createSession(int32_t sensorId, int32_t userId,
                                const std::shared_ptr<ISessionCallback>& callback,
                                std::shared_ptr<ISession>* out) override {
        if (sensorId != 0 || userId < 0 || !callback || !mDevice) {
            return ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
        }
        std::lock_guard lock(mLock);
        if (mSession && !mSession->closed()) {
            if (mSession->clientDead()) {
                ALOGW("Force-closing dead previous fingerprint session");
                mSession->forceClose();
            } else {
                ALOGE("Cannot create session: another session is active");
                return ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
            }
        }
        std::string path = "/data/vendor_de/" + std::to_string(userId) + "/fpdata";
        const int rc = mDevice->setActiveGroup(mDevice, userId, path.c_str());
        if (rc != 0) {
            ALOGE("Cannot select Goodix user %d: %d", userId, rc);
            return ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
        }
        auto session = ndk::SharedRefBase::make<Session>(mDevice, callback);
        const binder_status_t status = session->linkClientDeath();
        if (status != STATUS_OK) return ScopedAStatus::fromStatus(status);
        Session::setNotifyTarget(session);
        mSession = session;
        *out = session;
        return ScopedAStatus::ok();
    }

  private:
    GoodixDevice* const mDevice;
    std::mutex mLock;
    std::shared_ptr<Session> mSession;
};
}  // namespace

int main(int argc, char** argv) {
    const char* modulePath = nullptr;
    if (argc == 3 && strcmp(argv[1], "--module") == 0) {
        modulePath = argv[2];
    } else if (argc != 1) {
        ALOGE("Usage: %s [--module path]", argv[0]);
        return 2;
    }

    const hw_module_t* module = nullptr;
    if (modulePath != nullptr) {
        void* handle = dlopen(modulePath, RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            ALOGE("dlopen(%s) failed: %s", modulePath, dlerror());
            return 1;
        }
        module = static_cast<const hw_module_t*>(dlsym(handle, HAL_MODULE_INFO_SYM_AS_STR));
    } else if (hw_get_module(kModuleId, &module) != 0) {
        ALOGE("Cannot load %s", kModuleId);
        return 1;
    }

    if (!module || module->tag != HARDWARE_MODULE_TAG || !module->id ||
        strcmp(module->id, kModuleId) != 0 || !module->methods || !module->methods->open) {
        ALOGE("Not a Goodix hardware module");
        return 1;
    }
    if (!checkForcePathBinding(module)) {
        ALOGE("Goodix did not bind get_force_path to this executable");
        return 1;
    }
    if (!mvenus::setupResetLockout(module)) {
        ALOGE("Failed to bind Goodix resetLockout interposer");
        return 1;
    }

    hw_device_t* hw = nullptr;
    const int result = module->methods->open(module, nullptr, &hw);
    if (result != 0 || !hw) {
        ALOGE("Goodix device open failed: %d", result);
        return 1;
    }
    auto* device = reinterpret_cast<GoodixDevice*>(hw);
    if (hw->version != 0x201 || !device->setNotify || !device->generateChallenge ||
        !device->revokeChallenge || !device->enroll || !device->getAuthenticatorId ||
        !device->invalidateAuthenticatorId || !device->cancel || !device->enumerate ||
        !device->remove || !device->setActiveGroup || !device->authenticate ||
        !device->resetLockout || device->setNotify(device, Session::notify) != 0) {
        ALOGE("Unsupported Goodix device ABI (version=0x%x)", hw->version);
        if (hw->close) hw->close(hw);
        return 1;
    }

    auto service = ndk::SharedRefBase::make<Fingerprint>(device);
    const std::string instance = std::string(IFingerprint::descriptor) + "/default";
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    ABinderProcess_startThreadPool();
    if (AServiceManager_addService(service->asBinder().get(), instance.c_str()) != STATUS_OK) {
        ALOGE("Cannot register %s", instance.c_str());
        if (hw->close) hw->close(hw);
        return 1;
    }
    ALOGI("Registered %s", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}
