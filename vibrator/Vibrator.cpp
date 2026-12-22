/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "android.hardware.vibrator-service.mvenus"

#include <aidl/android/hardware/vibrator/BnVibrator.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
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
constexpr const char* kEffectIdPath = "/sys/class/leds/vibrator/effect_id";
constexpr const char* kGainPath = "/sys/class/leds/vibrator/gain";

constexpr int32_t kMaxConstantDurationMs = 65535;

// Linux EV_FF / QTI-compatible magnitude thresholds expected by FourSemi FS3001
constexpr int16_t kMinMagnitude = 0x3fff;
constexpr int16_t kLightMagnitude = 0x3fff;
constexpr int16_t kMediumMagnitude = 0x5fff;
constexpr int16_t kStrongMagnitude = 0x7fff;

// FS3001 sysfs gain levels (0x2A / 0x48 / 0x80) for hardware RAM waveforms
constexpr int32_t kSysfsGainLight = 42;
constexpr int32_t kSysfsGainMedium = 72;
constexpr int32_t kSysfsGainStrong = 128;

// Lighter gain tier for TICK / TEXTURE_TICK using 30200 (RAM seq 2)
constexpr int32_t kSysfsTickGainLight = 32;
constexpr int32_t kSysfsTickGainMedium = 54;
constexpr int32_t kSysfsTickGainStrong = 96;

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
        int fd = TEMP_FAILURE_RETRY(open(devPath.c_str(), O_RDONLY | O_CLOEXEC));
        if (fd < 0) {
            continue;
        }

        char name[64] = {};
        if (TEMP_FAILURE_RETRY(ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name)) < 0) {
            close(fd);
            continue;
        }

        if (strcmp(name, kHapticDevName) != 0) {
            close(fd);
            continue;
        }

        close(fd);
        fd = TEMP_FAILURE_RETRY(open(devPath.c_str(), O_RDWR | O_CLOEXEC));
        if (fd < 0) {
            PLOG(ERROR) << "Failed to open " << devPath << " read-write";
            continue;
        }

        uint8_t ffBits[(FF_CNT + 7) / 8] = {};
        if (TEMP_FAILURE_RETRY(ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ffBits)), ffBits)) < 0) {
            close(fd);
            continue;
        }

        if (testBit(FF_CONSTANT, ffBits)) {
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

// Single reusable, cancelable timer worker so on()/perform() never spawn
// detached threads and off() cancels pending completion callbacks immediately.
class CallbackTimer {
  public:
    CallbackTimer() : mWorker([this] { run(); }) {}
    ~CallbackTimer() {
        {
            std::lock_guard<std::mutex> lock(mLock);
            mStopped = true;
            mPendingCallback = nullptr;
            mHasTask = false;
        }
        mCv.notify_one();
        if (mWorker.joinable()) {
            mWorker.join();
        }
    }

    void schedule(std::chrono::steady_clock::time_point deadline,
                  std::shared_ptr<IVibratorCallback> callback) {
        std::shared_ptr<IVibratorCallback> oldCb;
        {
            std::lock_guard<std::mutex> lock(mLock);
            oldCb = std::move(mPendingCallback);
            mDeadline = deadline;
            mPendingCallback = std::move(callback);
            mHasTask = (mPendingCallback != nullptr);
            ++mGeneration;
        }
        mCv.notify_one();
        if (oldCb) {
            oldCb->onComplete();
        }
    }

    void cancel(bool notify = false) {
        std::shared_ptr<IVibratorCallback> cb;
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (notify) {
                cb = std::move(mPendingCallback);
            }
            mPendingCallback = nullptr;
            mHasTask = false;
            ++mGeneration;
        }
        mCv.notify_one();
        if (cb) {
            cb->onComplete();
        }
    }

  private:
    void run() {
        std::unique_lock<std::mutex> lock(mLock);
        while (true) {
            if (!mHasTask) {
                mCv.wait(lock, [this] { return mStopped || mHasTask; });
            } else {
                const uint64_t gen = mGeneration;
                const auto deadline = mDeadline;
                mCv.wait_until(lock, deadline, [this, gen, deadline] {
                    return mStopped || mGeneration != gen ||
                           std::chrono::steady_clock::now() >= deadline;
                });
                if (mStopped) {
                    return;
                }
                if (mGeneration != gen || !mHasTask) {
                    continue;
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    auto cb = std::move(mPendingCallback);
                    mPendingCallback = nullptr;
                    mHasTask = false;
                    lock.unlock();
                    if (cb) {
                        cb->onComplete();
                    }
                    lock.lock();
                }
            }
            if (mStopped) {
                return;
            }
        }
    }

    std::mutex mLock;
    std::condition_variable mCv;
    std::shared_ptr<IVibratorCallback> mPendingCallback;
    std::chrono::steady_clock::time_point mDeadline{};
    uint64_t mGeneration = 0;
    bool mHasTask = false;
    bool mStopped = false;
    std::thread mWorker;
};

// Map Android predefined effects to stock Flyme FS3001 hardware RAM waveforms (mz_id).
// With bypass_system_gain=1 (stock default), haptic.ko honours /sys/class/leds/vibrator/gain
// specifically for mz_id 30200 (RAM seq 2, crisp click) and 30201 (RAM seq 1, heavy click).
bool mapEffect(Effect effect, int32_t* mzEffectId, int32_t* durationMs, bool* isTick) {
    *isTick = false;
    switch (effect) {
        case Effect::TEXTURE_TICK:
            *mzEffectId = 30200;
            *durationMs = 25;
            *isTick = true;
            return true;
        case Effect::TICK:
            *mzEffectId = 30200;
            *durationMs = 25;
            *isTick = true;
            return true;
        case Effect::POP:
            *mzEffectId = 30200;
            *durationMs = 40;
            return true;
        case Effect::CLICK:
            *mzEffectId = 30200;
            *durationMs = 40;
            return true;
        case Effect::DOUBLE_CLICK:
            *mzEffectId = 31003;
            *durationMs = 120;
            return true;
        case Effect::THUD:
            *mzEffectId = 30201;
            *durationMs = 50;
            return true;
        case Effect::HEAVY_CLICK:
            *mzEffectId = 30201;
            *durationMs = 50;
            return true;
        default:
            return false;
    }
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
        mTimer.cancel(false);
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
        mTimer.cancel(true);
        std::lock_guard<std::mutex> lock(mLock);
        mUserMagnitude = kStrongMagnitude;
        if (mFd >= 0) {
            stopLocked();
        }
        writeSysfs(kActivatePath, "0");
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus on(int32_t timeoutMs,
                          const std::shared_ptr<IVibratorCallback>& callback) override {
        if (timeoutMs <= 0) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }

        const int32_t effectiveMs = std::min(timeoutMs, kMaxConstantDurationMs);
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mFd >= 0) {
                if (mSupportGain) {
                    setGainLocked(mUserMagnitude);
                }
                if (!playConstantLocked(effectiveMs, mUserMagnitude)) {
                    return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
                }
            } else {
                if (!writeSysfs(kDurationPath, std::to_string(effectiveMs)) ||
                    !writeSysfs(kActivatePath, "1")) {
                    return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
                }
            }
        }

        if (callback != nullptr) {
            mTimer.schedule(
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(effectiveMs),
                    callback);
        } else {
            mTimer.cancel(true);
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus perform(Effect effect, EffectStrength strength,
                               const std::shared_ptr<IVibratorCallback>& callback,
                               int32_t* _aidl_return) override {
        int32_t mzEffectId = 0;
        int32_t durationMs = 0;
        bool isTick = false;
        if (!mapEffect(effect, &mzEffectId, &durationMs, &isTick)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }

        int16_t mag = kStrongMagnitude;
        int32_t sysfsGain = isTick ? kSysfsTickGainStrong : kSysfsGainStrong;
        switch (strength) {
            case EffectStrength::LIGHT:
                mag = kLightMagnitude;
                sysfsGain = isTick ? kSysfsTickGainLight : kSysfsGainLight;
                break;
            case EffectStrength::MEDIUM:
                mag = kMediumMagnitude;
                sysfsGain = isTick ? kSysfsTickGainMedium : kSysfsGainMedium;
                break;
            case EffectStrength::STRONG:
                mag = kStrongMagnitude;
                sysfsGain = isTick ? kSysfsTickGainStrong : kSysfsGainStrong;
                break;
            default:
                return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }

        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mFd >= 0) {
                stopLocked();
            }
            bool played = writeSysfs(kGainPath, std::to_string(sysfsGain)) &&
                          writeSysfs(kEffectIdPath, std::to_string(mzEffectId)) &&
                          writeSysfs(kActivatePath, "1");
            if (!played) {
                if (mFd >= 0) {
                    if (mSupportGain) {
                        setGainLocked(mag);
                    }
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
        }

        if (callback != nullptr) {
            mTimer.schedule(
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(durationMs),
                    callback);
        } else {
            mTimer.cancel(true);
        }

        *_aidl_return = durationMs;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getSupportedEffects(std::vector<Effect>* _aidl_return) override {
        *_aidl_return = {
                Effect::CLICK,
                Effect::DOUBLE_CLICK,
                Effect::TICK,
                Effect::THUD,
                Effect::POP,
                Effect::HEAVY_CLICK,
                Effect::TEXTURE_TICK,
        };
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setAmplitude(float amplitude) override {
        if (!(amplitude > 0.0f && amplitude <= 1.0f)) {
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
        mUserMagnitude = mag;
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

    ndk::ScopedAStatus getSupportedBraking(std::vector<Braking>* /*_aidl_return*/) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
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
        effect.replay.length = static_cast<uint16_t>(std::min(timeoutMs, kMaxConstantDurationMs));
        effect.replay.delay = 0;

        if (TEMP_FAILURE_RETRY(ioctl(mFd, EVIOCSFF, &effect)) < 0) {
            PLOG(ERROR) << "ioctl EVIOCSFF (FF_CONSTANT) failed";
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
    int16_t mUserMagnitude = kStrongMagnitude;
    CallbackTimer mTimer;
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
