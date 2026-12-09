/*
 * SPDX-FileCopyrightText: 2024 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "android.hardware.vibrator-service.mvenus"

#include <aidl/android/hardware/vibrator/BnVibrator.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/stringprintf.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aidl::android::hardware::vibrator {

namespace {

constexpr const char* kInputDir = "/dev/input";
constexpr const char* kHapticDevName = "fshaptic";
constexpr const char* kActivatePath = "/sys/class/leds/vibrator/activate";
constexpr const char* kDurationPath = "/sys/class/leds/vibrator/duration";

// Linux EV_FF / QTI-compatible magnitude thresholds expected by FourSemi FS3001
constexpr int16_t kMinMagnitude = 0x3fff;
constexpr int16_t kLightMagnitude = 0x3fff;
constexpr int16_t kMediumMagnitude = 0x5fff;
constexpr int16_t kStrongMagnitude = 0x7fff;

static inline bool testBit(int bit, const uint8_t* array) {
    return (array[bit / 8] & (1 << (bit % 8))) != 0;
}

bool writeSysfs(const char* path, const std::string& val) {
    if (!::android::base::WriteStringToFile(val, path)) {
        PLOG(ERROR) << "Failed to write '" << val << "' to " << path;
        return false;
    }
    return true;
}

int openFshapticDevice(bool* supportGain) {
    DIR* dir = opendir(kInputDir);
    if (!dir) {
        PLOG(ERROR) << "Failed to open " << kInputDir;
        return -1;
    }

    int foundFd = -1;
    struct dirent* de;
    while ((de = readdir(dir)) != nullptr) {
        if (strncmp(de->d_name, "event", 5) != 0) {
            continue;
        }
        std::string devPath = std::string(kInputDir) + "/" + de->d_name;
        int fd = TEMP_FAILURE_RETRY(open(devPath.c_str(), O_RDWR));
        if (fd < 0) {
            continue;
        }

        char name[64] = {};
        if (TEMP_FAILURE_RETRY(ioctl(fd, EVIOCGNAME(sizeof(name)), name)) < 0) {
            close(fd);
            continue;
        }

        if (strcmp(name, kHapticDevName) != 0) {
            close(fd);
            continue;
        }

        uint8_t ffBits[(FF_CNT + 7) / 8] = {};
        if (TEMP_FAILURE_RETRY(ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ffBits)), ffBits)) < 0) {
            close(fd);
            continue;
        }

        if (testBit(FF_CONSTANT, ffBits) || testBit(FF_PERIODIC, ffBits)) {
            *supportGain = testBit(FF_GAIN, ffBits);
            LOG(INFO) << "Opened " << name << " at " << devPath
                      << " (FF_GAIN=" << (*supportGain ? "true" : "false") << ")";
            foundFd = fd;
            break;
        }
        close(fd);
    }

    closedir(dir);
    return foundFd;
}

int16_t amplitudeToMagnitude(float amplitude) {
    amplitude = std::clamp(amplitude, 0.0f, 1.0f);
    int mag = static_cast<int>(
            std::lround(kMinMagnitude + amplitude * (kStrongMagnitude - kMinMagnitude)));
    return static_cast<int16_t>(std::clamp<int>(mag, kMinMagnitude, kStrongMagnitude));
}

class Vibrator : public BnVibrator {
  public:
    Vibrator() {
        mFd = openFshapticDevice(&mSupportGain);
        if (mFd < 0) {
            LOG(WARNING) << "fshaptic input device not found, falling back to sysfs";
        }
    }

    ~Vibrator() override {
        if (mFd >= 0) {
            if (mCurrEffectId >= 0) {
                TEMP_FAILURE_RETRY(ioctl(mFd, EVIOCRMFF, mCurrEffectId));
            }
            close(mFd);
        }
    }

    ndk::ScopedAStatus getCapabilities(int32_t* _aidl_return) override {
        int32_t caps = IVibrator::CAP_ON_CALLBACK | IVibrator::CAP_PERFORM_CALLBACK;
        if (mFd >= 0 && mSupportGain) {
            caps |= IVibrator::CAP_AMPLITUDE_CONTROL;
        }
        *_aidl_return = caps;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus off() override {
        mGeneration.fetch_add(1);
        std::lock_guard<std::mutex> lock(mLock);
        if (mFd >= 0) {
            stopLocked();
        } else {
            writeSysfs(kActivatePath, "0");
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus on(int32_t timeoutMs,
                          const std::shared_ptr<IVibratorCallback>& callback) override {
        if (timeoutMs <= 0) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }

        const uint64_t gen = mGeneration.fetch_add(1) + 1;
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mFd >= 0) {
                if (!playConstantLocked(timeoutMs, mCurrMagnitude)) {
                    return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
                }
            } else {
                if (!writeSysfs(kDurationPath, std::to_string(timeoutMs)) ||
                    !writeSysfs(kActivatePath, "1")) {
                    return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
                }
            }
        }

        if (callback != nullptr) {
            std::thread([this, timeoutMs, gen, callback]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(timeoutMs));
                if (mGeneration.load() == gen) {
                    callback->onComplete();
                }
            }).detach();
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus perform(Effect effect, EffectStrength strength,
                               const std::shared_ptr<IVibratorCallback>& callback,
                               int32_t* _aidl_return) override {
        int32_t durationMs = 0;
        switch (effect) {
            case Effect::TEXTURE_TICK:
                durationMs = 10;
                break;
            case Effect::TICK:
                durationMs = 14;
                break;
            case Effect::POP:
                durationMs = 18;
                break;
            case Effect::CLICK:
                durationMs = 22;
                break;
            case Effect::THUD:
                durationMs = 28;
                break;
            case Effect::HEAVY_CLICK:
                durationMs = 35;
                break;
            case Effect::DOUBLE_CLICK:
                durationMs = 50;
                break;
            default:
                return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }

        int16_t mag = kStrongMagnitude;
        switch (strength) {
            case EffectStrength::LIGHT:
                mag = kLightMagnitude;
                break;
            case EffectStrength::MEDIUM:
                mag = kMediumMagnitude;
                break;
            case EffectStrength::STRONG:
                mag = kStrongMagnitude;
                break;
            default:
                return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }

        const uint64_t gen = mGeneration.fetch_add(1) + 1;
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mFd >= 0) {
                setGainLocked(mag);
                if (!playConstantLocked(durationMs, mag)) {
                    return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
                }
            } else {
                if (!writeSysfs(kDurationPath, std::to_string(durationMs)) ||
                    !writeSysfs(kActivatePath, "1")) {
                    return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
                }
            }
        }

        if (callback != nullptr) {
            std::thread([this, durationMs, gen, callback]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(durationMs));
                if (mGeneration.load() == gen) {
                    callback->onComplete();
                }
            }).detach();
        }

        *_aidl_return = durationMs;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getSupportedEffects(std::vector<Effect>* _aidl_return) override {
        *_aidl_return = {
                Effect::CLICK,       Effect::DOUBLE_CLICK, Effect::TICK,
                Effect::THUD,        Effect::POP,          Effect::HEAVY_CLICK,
                Effect::TEXTURE_TICK,
        };
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setAmplitude(float amplitude) override {
        if (amplitude <= 0.0f || amplitude > 1.0f) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (mFd < 0 || !mSupportGain) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }

        std::lock_guard<std::mutex> lock(mLock);
        const int16_t mag = amplitudeToMagnitude(amplitude);
        if (!setGainLocked(mag)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setExternalControl(bool /*enabled*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getCompositionDelayMax(int32_t* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getCompositionSizeMax(int32_t* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getSupportedPrimitives(std::vector<CompositePrimitive>* _aidl_return) override {
        *_aidl_return = {};
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPrimitiveDuration(CompositePrimitive /*primitive*/,
                                            int32_t* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus compose(const std::vector<CompositeEffect>& /*composite*/,
                               const std::shared_ptr<IVibratorCallback>& /*callback*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getSupportedAlwaysOnEffects(std::vector<Effect>* _aidl_return) override {
        *_aidl_return = {};
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus alwaysOnEnable(int32_t /*id*/, Effect /*effect*/,
                                      EffectStrength /*strength*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus alwaysOnDisable(int32_t /*id*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getResonantFrequency(float* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getQFactor(float* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getFrequencyResolution(float* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getFrequencyMinimum(float* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getBandwidthAmplitudeMap(std::vector<float>* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getPwlePrimitiveDurationMax(int32_t* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getPwleCompositionSizeMax(int32_t* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus getSupportedBraking(std::vector<Braking>* _aidl_return) override {
        *_aidl_return = {};
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus composePwle(const std::vector<PrimitivePwle>& /*composite*/,
                                   const std::shared_ptr<IVibratorCallback>& /*callback*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

  private:
    bool setGainLocked(int16_t magnitude) {
        struct input_event ie = {};
        ie.type = EV_FF;
        ie.code = FF_GAIN;
        ie.value = magnitude;
        if (TEMP_FAILURE_RETRY(write(mFd, &ie, sizeof(ie))) < 0) {
            PLOG(ERROR) << "Failed to write FF_GAIN=" << magnitude;
            return false;
        }
        mCurrMagnitude = magnitude;
        return true;
    }

    void stopLocked() {
        if (mCurrEffectId >= 0) {
            struct input_event play = {};
            play.type = EV_FF;
            play.code = mCurrEffectId;
            play.value = 0;
            TEMP_FAILURE_RETRY(write(mFd, &play, sizeof(play)));
            TEMP_FAILURE_RETRY(ioctl(mFd, EVIOCRMFF, mCurrEffectId));
            mCurrEffectId = -1;
        }
    }

    bool playConstantLocked(int32_t timeoutMs, int16_t magnitude) {
        stopLocked();

        struct ff_effect effect = {};
        effect.type = FF_CONSTANT;
        effect.id = -1;
        effect.u.constant.level = magnitude;
        effect.replay.length = static_cast<uint16_t>(std::min<int32_t>(timeoutMs, 65535));
        effect.replay.delay = 0;

        if (TEMP_FAILURE_RETRY(ioctl(mFd, EVIOCSFF, &effect)) < 0) {
            PLOG(ERROR) << "ioctl EVIOCSFF failed";
            return false;
        }
        mCurrEffectId = effect.id;

        struct input_event play = {};
        play.type = EV_FF;
        play.code = mCurrEffectId;
        play.value = 1;
        if (TEMP_FAILURE_RETRY(write(mFd, &play, sizeof(play))) < 0) {
            PLOG(ERROR) << "write EV_FF play failed";
            TEMP_FAILURE_RETRY(ioctl(mFd, EVIOCRMFF, mCurrEffectId));
            mCurrEffectId = -1;
            return false;
        }
        return true;
    }

    std::mutex mLock;
    int mFd = -1;
    bool mSupportGain = false;
    int16_t mCurrEffectId = -1;
    int16_t mCurrMagnitude = kStrongMagnitude;
    std::atomic<uint64_t> mGeneration{0};
};

}  // namespace

}  // namespace aidl::android::hardware::vibrator

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto vib = ndk::SharedRefBase::make<aidl::android::hardware::vibrator::Vibrator>();

    const std::string instance =
            std::string(aidl::android::hardware::vibrator::Vibrator::descriptor) + "/default";
    binder_status_t status =
            AServiceManager_addService(vib->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK);

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
