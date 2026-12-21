/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "SensorsSubHal.h"

#include <android-base/logging.h>
#include <dlfcn.h>

#include <algorithm>
#include <utility>

using ::android::hardware::sensors::V1_0::SensorFlagBits;
using ::android::hardware::sensors::V2_0::implementation::ScopedWakelock;
using ::android::hardware::sensors::V2_1::implementation::ISensorsSubHal;

namespace android::hardware::sensors::V2_1::subhal::implementation::wrapper {

namespace {
constexpr char kLibrary[] = BACKEND_SUBHAL_LIB_NAME;
constexpr char kRaiseSensorType[] = "com.meizu.sensor.raise";
constexpr int64_t kRaiseSamplingPeriodNs = 200'000'000;

template <typename Info>
void updateWakeupHandles(std::unordered_set<int32_t>& handles, const hidl_vec<Info>& sensors) {
    for (size_t i = 0; i < sensors.size(); ++i) {
        const auto& info = sensors[i];
        if (info.flags & SensorFlagBits::WAKE_UP) {
            handles.insert(info.sensorHandle);
        } else {
            handles.erase(info.sensorHandle);
        }
    }
}
}  // namespace

SensorsSubHal::SensorsSubHal() {
    // Keep the backend loaded for the lifetime of its static sub-HAL and worker threads.
    void* library = dlopen(kLibrary, RTLD_NOW | RTLD_LOCAL);
    CHECK(library != nullptr) << "Cannot load " << kLibrary << ": " << dlerror();
    auto getSubHal = reinterpret_cast<ISensorsSubHal* (*)(uint32_t*)>(
            dlsym(library, "sensorsHalGetSubHal_2_1"));
    CHECK(getSubHal != nullptr) << "Missing sensorsHalGetSubHal_2_1 in " << kLibrary;
    uint32_t version = 0;
    mImpl = getSubHal(&version);
    CHECK(mImpl != nullptr && version == SUB_HAL_2_1_VERSION)
            << "Invalid sub-HAL ABI in " << kLibrary;

    const auto result = mImpl->getSensorsList_2_1([this](const auto& sensors) {
        mSensors = sensors;
        SensorInfo* raise = nullptr;
        for (size_t i = 0; i < mSensors.size(); ++i) {
            auto& info = mSensors[i];
            if (info.type == SensorType::PICK_UP_GESTURE) return;
            if (!raise && info.typeAsString == kRaiseSensorType &&
                (info.flags & SensorFlagBits::WAKE_UP)) {
                raise = &info;
            }
        }
        if (!raise) {
            LOG(WARNING) << "No Meizu raise sensor found";
            return;
        }
        mPickupHandle = raise->sensorHandle;
        mRaiseType = raise->type;
        raise->name = "Meizu Pick Up Gesture";
        raise->type = SensorType::PICK_UP_GESTURE;
        raise->typeAsString = "android.sensor.pick_up_gesture";
        raise->flags = SensorFlagBits::WAKE_UP | SensorFlagBits::ONE_SHOT_MODE;
        raise->maxRange = 1.0f;
        raise->resolution = 1.0f;
        raise->minDelay = -1;
        raise->maxDelay = 0;
        raise->fifoReservedEventCount = 0;
        raise->fifoMaxEventCount = 0;
        raise->requiredPermission = "";
    });
    CHECK(result.isOk()) << "Cannot read sensor list from " << kLibrary;
    if (mPickupHandle >= 0) mWorker = std::thread(&SensorsSubHal::run, this);
}

SensorsSubHal::~SensorsSubHal() {
    {
        std::lock_guard lock(mStateMutex);
        mStop = true;
    }
    mCondition.notify_one();
    if (mWorker.joinable()) mWorker.join();
}

Return<void> SensorsSubHal::getSensorsList_2_1(ISensors::getSensorsList_2_1_cb callback) {
    callback(mSensors);
    return Void();
}

Return<Result> SensorsSubHal::initialize(const sp<IHalProxyCallback>& callback) {
    if (callback == nullptr) return Result::BAD_VALUE;
    std::lock_guard operationLock(mOperationMutex);
    {
        std::lock_guard lock(mStateMutex);
        mCallback = callback;
        mArmed = false;
        mDisablePending = false;
        mRaiseGesture.reset();
        mWakeupHandles.clear();
        updateWakeupHandles(mWakeupHandles, mSensors);
    }
    auto result = mImpl->initialize(this);
    if (result.isOk() && result == Result::OK) mRaiseActive = false;
    return result;
}

Return<Result> SensorsSubHal::setOperationMode(OperationMode mode) {
    std::lock_guard operationLock(mOperationMutex);
    return mImpl->setOperationMode(mode);
}

Return<Result> SensorsSubHal::disableRaiseSensor() {
    auto result = mImpl->activate(mPickupHandle, false);
    if (result.isOk() && result == Result::OK) mRaiseActive = false;
    return result;
}

Return<Result> SensorsSubHal::activate(int32_t sensorHandle, bool enabled) {
    if (!isPickupHandle(sensorHandle)) return mImpl->activate(sensorHandle, enabled);
    std::lock_guard operationLock(mOperationMutex);
    {
        std::lock_guard lock(mStateMutex);
        if (enabled && mArmed) return Result::OK;
        mDisablePending = false;
        mArmed = false;
        mRaiseGesture.reset();
    }
    if (!enabled) return disableRaiseSensor();
    if (mRaiseActive) {
        auto result = disableRaiseSensor();
        if (!result.isOk() || result != Result::OK) return result;
    }
    auto batchResult = mImpl->batch(sensorHandle, kRaiseSamplingPeriodNs, 0);
    if (!batchResult.isOk() || batchResult != Result::OK) return batchResult;
    {
        std::lock_guard lock(mStateMutex);
        mArmed = true;
    }
    auto result = mImpl->activate(sensorHandle, true);
    if (result.isOk() && result == Result::OK) {
        mRaiseActive = true;
    } else {
        std::lock_guard lock(mStateMutex);
        mArmed = false;
    }
    return result;
}

Return<Result> SensorsSubHal::batch(int32_t sensorHandle, int64_t samplingPeriodNs,
                                    int64_t maxReportLatencyNs) {
    if (!isPickupHandle(sensorHandle)) {
        return mImpl->batch(sensorHandle, samplingPeriodNs, maxReportLatencyNs);
    }
    if (samplingPeriodNs < 0 || maxReportLatencyNs < 0) return Result::BAD_VALUE;
    std::lock_guard operationLock(mOperationMutex);
    return mImpl->batch(sensorHandle, kRaiseSamplingPeriodNs, 0);
}

Return<Result> SensorsSubHal::flush(int32_t sensorHandle) {
    if (isPickupHandle(sensorHandle)) return Result::BAD_VALUE;
    return mImpl->flush(sensorHandle);
}

Return<Result> SensorsSubHal::injectSensorData_2_1(const Event& event) {
    if (isPickupHandle(event.sensorHandle)) return Result::INVALID_OPERATION;
    return mImpl->injectSensorData_2_1(event);
}

Return<void> SensorsSubHal::registerDirectChannel(const SharedMemInfo& mem,
                                                  ISensors::registerDirectChannel_cb callback) {
    return mImpl->registerDirectChannel(mem, callback);
}

Return<Result> SensorsSubHal::unregisterDirectChannel(int32_t channelHandle) {
    return mImpl->unregisterDirectChannel(channelHandle);
}

Return<void> SensorsSubHal::configDirectReport(int32_t sensorHandle, int32_t channelHandle,
                                               RateLevel rate,
                                               ISensors::configDirectReport_cb callback) {
    if (isPickupHandle(sensorHandle)) {
        callback(Result::INVALID_OPERATION, 0);
        return Void();
    }
    return mImpl->configDirectReport(sensorHandle, channelHandle, rate, callback);
}

Return<void> SensorsSubHal::debug(const hidl_handle& fd, const hidl_vec<hidl_string>& args) {
    return mImpl->debug(fd, args);
}

const std::string SensorsSubHal::getName() {
    return mImpl->getName();
}

sp<IHalProxyCallback> SensorsSubHal::getCallback() {
    std::lock_guard lock(mStateMutex);
    return mCallback;
}

Return<void> SensorsSubHal::onDynamicSensorsConnected(const hidl_vec<V1_0::SensorInfo>& sensors) {
    {
        std::lock_guard lock(mStateMutex);
        updateWakeupHandles(mWakeupHandles, sensors);
    }
    return getCallback()->onDynamicSensorsConnected(sensors);
}

Return<void> SensorsSubHal::onDynamicSensorsConnected_2_1(const hidl_vec<SensorInfo>& sensors) {
    {
        std::lock_guard lock(mStateMutex);
        updateWakeupHandles(mWakeupHandles, sensors);
    }
    return getCallback()->onDynamicSensorsConnected_2_1(sensors);
}

Return<void> SensorsSubHal::onDynamicSensorsDisconnected(const hidl_vec<int32_t>& handles) {
    {
        std::lock_guard lock(mStateMutex);
        for (size_t i = 0; i < handles.size(); ++i) mWakeupHandles.erase(handles[i]);
    }
    return getCallback()->onDynamicSensorsDisconnected(handles);
}

void SensorsSubHal::postEvents(const std::vector<Event>& events, ScopedWakelock wakelock) {
    const auto callback = getCallback();
    if (events.empty() || callback == nullptr) return;
    if (mPickupHandle < 0 ||
        std::none_of(
                events.begin(), events.end(),
                [this](const auto& event) { return event.sensorHandle == mPickupHandle; })) {
        callback->postEvents(events, std::move(wakelock));
        return;
    }

    std::vector<Event> output;
    output.reserve(events.size());
    bool wakeup = false;
    bool disable = false;
    {
        std::lock_guard lock(mStateMutex);
        for (const auto& event : events) {
            if (event.sensorHandle == mPickupHandle) {
                if (!mArmed || event.sensorType != mRaiseType ||
                    !mRaiseGesture.update(event.u.scalar)) {
                    continue;
                }
                mArmed = false;
                mDisablePending = true;
                disable = true;
                Event pickup = event;
                pickup.sensorType = SensorType::PICK_UP_GESTURE;
                pickup.u.scalar = 1.0f;
                output.push_back(pickup);
            } else {
                output.push_back(event);
            }
            wakeup |= mWakeupHandles.count(event.sensorHandle) != 0;
        }
    }
    if (disable) mCondition.notify_one();
    if (!output.empty()) {
        auto outputWakelock = callback->createScopedWakelock(wakeup);
        callback->postEvents(output, std::move(outputWakelock));
    }
}

ScopedWakelock SensorsSubHal::createScopedWakelock(bool lock) {
    return getCallback()->createScopedWakelock(lock);
}

void SensorsSubHal::run() {
    for (;;) {
        {
            std::unique_lock lock(mStateMutex);
            mCondition.wait(lock, [this] { return mStop || mDisablePending; });
            if (mStop) return;
        }
        std::lock_guard operationLock(mOperationMutex);
        {
            std::lock_guard lock(mStateMutex);
            if (!mDisablePending) continue;
            mDisablePending = false;
        }
        // The backend may hold internal locks while posting events. Disable outside its callback.
        const auto result = disableRaiseSensor();
        if (!result.isOk() || result != Result::OK) LOG(ERROR) << "Cannot deactivate pickup sensor";
    }
}

}  // namespace android::hardware::sensors::V2_1::subhal::implementation::wrapper

ISensorsSubHal* sensorsHalGetSubHal_2_1(uint32_t* version) {
    using ::android::hardware::sensors::V2_1::subhal::implementation::wrapper::SensorsSubHal;
    static const auto subHal = ::android::sp<SensorsSubHal>::make();
    *version = SUB_HAL_2_1_VERSION;
    return subHal.get();
}
