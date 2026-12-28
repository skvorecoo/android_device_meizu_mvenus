/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "android.hardware.vibrator-service.mvenus"

#include <aidl/android/hardware/vibrator/BnVibrator.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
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
constexpr const char* kF0Path = "/sys/class/leds/vibrator/f0";

constexpr int32_t kMaxConstantDurationMs = 65535;
constexpr int32_t kCompositionSizeMax = 256;
constexpr int32_t kCompositionDelayMaxMs = 1000;

// Linux EV_FF / QTI-compatible magnitude thresholds expected by FourSemi FS3001
constexpr int16_t kMinMagnitude = 0x3fff;
constexpr int16_t kLightMagnitude = 0x3fff;
constexpr int16_t kMediumMagnitude = 0x5fff;
constexpr int16_t kStrongMagnitude = 0x7fff;

// FlymeVibratorHelper uses these mBack tap/press gains for Soft/Default/Strong.
constexpr int32_t kSysfsGainLight = 65;
constexpr int32_t kSysfsGainMedium = 95;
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

bool playRam(int32_t effectId, int32_t gain) {
    return writeSysfs(kGainPath, std::to_string(gain)) &&
           writeSysfs(kEffectIdPath, std::to_string(effectId)) &&
           writeSysfs(kActivatePath, "1");
}

// Flyme maps 21000 and 30800 to RAM 3 at fixed gain 128. Use RAM 2
// for softer clicks and ramps, where the driver honors the requested gain.
constexpr int32_t kSharp = 21000;
constexpr int32_t kAdjustable = 30200;
constexpr int32_t kClickMs = 10;
constexpr int32_t kTickMs = 6;
constexpr int32_t kHeavyMs = 30;
constexpr int32_t kDoubleGapMs = 75;

struct PrimitivePattern {
    CompositePrimitive id;
    int32_t effectId;
    int32_t stepMs;
    std::vector<int32_t> gains;

    int32_t durationMs() const { return stepMs * static_cast<int32_t>(gains.size()); }
};

const PrimitivePattern kPatterns[] = {
        {CompositePrimitive::NOOP, 0, 0, {}},
        {CompositePrimitive::CLICK, kSharp, kClickMs, {128}},
        {CompositePrimitive::THUD, kAdjustable, kHeavyMs, {128}},
        {CompositePrimitive::QUICK_RISE, 30200, 18, {40, 72, 112}},
        {CompositePrimitive::SLOW_RISE, 30200, 24, {32, 44, 58, 76, 96, 116}},
        {CompositePrimitive::QUICK_FALL, 30200, 18, {112, 72, 40}},
        {CompositePrimitive::LIGHT_TICK, kSharp, kTickMs, {96}},
        {CompositePrimitive::LOW_TICK, kSharp, 10, {95}},
};

const PrimitivePattern* findPattern(CompositePrimitive id) {
    for (const auto& pattern : kPatterns) {
        if (pattern.id == id) return &pattern;
    }
    return nullptr;
}

struct Pulse {
    std::chrono::steady_clock::time_point start;
    int32_t effectId;
    int32_t gain;
};

// One cancelable worker for both completion callbacks and RAM compositions.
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
                  std::shared_ptr<IVibratorCallback> callback, std::vector<Pulse> pulses = {}) {
        std::shared_ptr<IVibratorCallback> oldCb;
        {
            std::lock_guard<std::mutex> lock(mLock);
            oldCb = std::move(mPendingCallback);
            mDeadline = deadline;
            mPendingCallback = std::move(callback);
            mPulses = std::move(pulses);
            mNext = 0;
            mHasTask = mPendingCallback != nullptr || !mPulses.empty();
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
            mPulses.clear();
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
                const auto deadline = mNext < mPulses.size() ? mPulses[mNext].start : mDeadline;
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
                if (mNext < mPulses.size()) {
                    // Serialize writes with cancel() so off() cannot be followed
                    // by a late pulse from the cancelled composition.
                    const auto& pulse = mPulses[mNext++];
                    if (pulse.effectId == 0) {
                        writeSysfs(kActivatePath, "0");
                    } else if (!playRam(pulse.effectId, pulse.gain)) {
                        mPulses.clear();
                        mDeadline = std::chrono::steady_clock::now();
                    }
                } else {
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
    std::vector<Pulse> mPulses;
    size_t mNext = 0;
    uint64_t mGeneration = 0;
    bool mHasTask = false;
    bool mStopped = false;
    std::thread mWorker;
};

// Map Android predefined effects to stock Flyme FS3001 hardware RAM waveforms (mz_id).
bool mapEffect(Effect effect, int32_t* mzEffectId, int32_t* durationMs, bool* isTick) {
    *isTick = false;
    *mzEffectId = kSharp;
    switch (effect) {
        case Effect::TEXTURE_TICK:
        case Effect::TICK:
            *durationMs = kTickMs;
            *isTick = true;
            return true;
        case Effect::POP:
            *durationMs = 15;
            return true;
        case Effect::CLICK:
            *durationMs = kClickMs;
            return true;
        case Effect::DOUBLE_CLICK:
            *durationMs = 2 * kClickMs + kDoubleGapMs;
            return true;
        case Effect::THUD:
        case Effect::HEAVY_CLICK:
            *mzEffectId = kAdjustable;
            *durationMs = kHeavyMs;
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
        // Reading f0 starts an active measurement. Do it once before accepting
        // effects, never during playback. FS3001 reports tenths of a Hz.
        std::string raw;
        int f0;
        if (::android::base::ReadFileToString(kF0Path, &raw) &&
            ::android::base::ParseInt(::android::base::Trim(raw), &f0, 1500, 3000)) {
            mResonantHz = f0 / 10.0f;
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
        int32_t caps = IVibrator::CAP_ON_CALLBACK | IVibrator::CAP_PERFORM_CALLBACK |
                       IVibrator::CAP_COMPOSE_EFFECTS;
        if (mResonantHz > 0) {
            caps |= IVibrator::CAP_GET_RESONANT_FREQUENCY;
        }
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
        mTimer.cancel(true);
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
                mzEffectId = kAdjustable;
                mag = kLightMagnitude;
                sysfsGain = isTick ? kSysfsTickGainLight : kSysfsGainLight;
                break;
            case EffectStrength::MEDIUM:
                mag = kMediumMagnitude;
                sysfsGain = mzEffectId == kAdjustable ? kSysfsGainStrong
                                                      : (isTick ? kSysfsTickGainMedium : kSysfsGainMedium);
                break;
            case EffectStrength::STRONG:
                mag = kStrongMagnitude;
                sysfsGain = isTick ? kSysfsTickGainStrong : kSysfsGainStrong;
                break;
            default:
                return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }

        bool ram;
        mTimer.cancel(true);
        {
            std::lock_guard<std::mutex> lock(mLock);
            stopLocked();
            ram = playRam(mzEffectId, sysfsGain);
            if (!ram) {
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

        const auto start = std::chrono::steady_clock::now();
        const auto end = start + std::chrono::milliseconds(durationMs);
        if (ram) {
            std::vector<Pulse> pulses;
            if (effect == Effect::DOUBLE_CLICK) {
                pulses.push_back({start + std::chrono::milliseconds(kClickMs), 0, 0});
                pulses.push_back({start + std::chrono::milliseconds(kClickMs + kDoubleGapMs),
                                  mzEffectId, sysfsGain});
            }
            pulses.push_back({end, 0, 0});
            mTimer.schedule(end, callback, std::move(pulses));
        } else if (callback) {
            mTimer.schedule(end, callback);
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

    ndk::ScopedAStatus getCompositionDelayMax(int32_t* result) override {
        *result = kCompositionDelayMaxMs;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getCompositionSizeMax(int32_t* result) override {
        *result = kCompositionSizeMax;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getSupportedPrimitives(std::vector<CompositePrimitive>* _aidl_return) override {
        _aidl_return->clear();
        for (const auto& pattern : kPatterns) {
            _aidl_return->push_back(pattern.id);
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPrimitiveDuration(CompositePrimitive primitive, int32_t* result) override {
        const auto* pattern = findPattern(primitive);
        if (!pattern) return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        *result = pattern->durationMs();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus compose(const std::vector<CompositeEffect>& composite,
                               const std::shared_ptr<IVibratorCallback>& callback) override {
        if (composite.empty() || composite.size() > kCompositionSizeMax) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        std::vector<Pulse> pulses;
        auto cursor = std::chrono::steady_clock::now();
        bool active = false;
        for (const auto& effect : composite) {
            const auto* pattern = findPattern(effect.primitive);
            if (!pattern) return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
            if (effect.delayMs < 0 || effect.delayMs > kCompositionDelayMaxMs ||
                !(effect.scale >= 0.0f && effect.scale <= 1.0f)) {
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
            }
            if (effect.delayMs > 0 && active) {
                pulses.push_back({cursor, 0, 0});
                active = false;
            }
            cursor += std::chrono::milliseconds(effect.delayMs);
            for (int32_t peak : pattern->gains) {
                // AIDL scale zero means the weakest perceptible pulse.
                constexpr int32_t minGain = 24;
                const int32_t gain = minGain + std::lround((peak - minGain) * effect.scale);
                // SystemUI sends very small nonzero scales for slider texture.
                // Keep those sharp, but honor the minimum at scale zero.
                const bool soft = effect.primitive == CompositePrimitive::LOW_TICK
                                          ? effect.scale == 0.0f
                                          : effect.scale < 0.6f;
                const int32_t id = pattern->effectId == kSharp && soft
                                           ? kAdjustable : pattern->effectId;
                pulses.push_back({cursor, id, gain});
                cursor += std::chrono::milliseconds(pattern->stepMs);
                active = true;
            }
        }
        if (active) pulses.push_back({cursor, 0, 0});
        mTimer.cancel(true);
        {
            std::lock_guard<std::mutex> lock(mLock);
            stopLocked();
        }
        mTimer.schedule(cursor, callback, std::move(pulses));
        return ndk::ScopedAStatus::ok();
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

    ndk::ScopedAStatus getResonantFrequency(float* frequency) override {
        if (mResonantHz <= 0) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
        *frequency = mResonantHz;
        return ndk::ScopedAStatus::ok();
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
    float mResonantHz = 0;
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
