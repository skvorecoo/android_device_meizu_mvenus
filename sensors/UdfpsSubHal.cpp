/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <V2_1/SubHal.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <log/log.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <utils/SystemClock.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using ::android::sp;
using ::android::hardware::hidl_handle;
using ::android::hardware::hidl_string;
using ::android::hardware::hidl_vec;
using ::android::hardware::Return;
using ::android::hardware::Void;
using ::android::hardware::sensors::V1_0::OperationMode;
using ::android::hardware::sensors::V1_0::RateLevel;
using ::android::hardware::sensors::V1_0::Result;
using ::android::hardware::sensors::V1_0::SensorFlagBits;
using ::android::hardware::sensors::V1_0::SharedMemInfo;
using ::android::hardware::sensors::V2_1::Event;
using ::android::hardware::sensors::V2_1::SensorInfo;
using ::android::hardware::sensors::V2_1::SensorType;
using ::android::hardware::sensors::V2_1::implementation::IHalProxyCallback;
using ::android::hardware::sensors::V2_1::implementation::ISensorsSubHal;

constexpr int32_t kUdfpsSensorHandle = 1;
constexpr const char* kTouchDeviceName = "main_touch";
constexpr const char* kGestureControlPath = "/sys/devices/virtual/meizu/tp/gesture_control";
constexpr uint16_t kKeyFodDown = 0x272;  // Vendor FOD key from goodix_core_gt9916
constexpr uint32_t kGestureMasterBit = 0x80000000u;
constexpr uint32_t kGestureFodBit = 0x01000000u;
constexpr float kDisplayWidth = 1264.0f;
constexpr float kDisplayHeight = 2780.0f;
constexpr float kUdfpsCenterX = 632.0f;
constexpr float kUdfpsCenterY = 2460.0f;
constexpr float kUdfpsMaxOffset = 200.0f;

int tryOpenTouchPath(const std::string& path) {
    int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char name[128] = {0};
    if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
        strcmp(name, kTouchDeviceName) == 0) {
        return fd;
    }
    close(fd);
    return -1;
}

int openTouchInputDevice(std::string* cachedPath) {
    if (cachedPath != nullptr && !cachedPath->empty()) {
        int fd = tryOpenTouchPath(*cachedPath);
        if (fd >= 0) {
            return fd;
        }
        cachedPath->clear();
    }

    DIR* dir = opendir("/dev/input");
    if (!dir) {
        ALOGE("Failed to open /dev/input: %s", strerror(errno));
        return -1;
    }

    int foundFd = -1;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (strncmp(entry->d_name, "event", 5) != 0) {
            continue;
        }
        std::string path = std::string("/dev/input/") + entry->d_name;
        int fd = tryOpenTouchPath(path);
        if (fd >= 0) {
            ALOGI("Opened %s at %s", kTouchDeviceName, path.c_str());
            if (cachedPath != nullptr) {
                *cachedPath = path;
            }
            foundFd = fd;
            break;
        }
    }
    closedir(dir);
    return foundFd;
}

bool readGestureMask(uint32_t* outMask) {
    int fd = open(kGestureControlPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    char buf[64] = {0};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return false;
    }
    // goodix_core_gt9916 gesture_control_show formats as "hxl: 0x%08x \n"
    const char* hex = strstr(buf, "0x");
    if (!hex) {
        hex = strstr(buf, "0X");
    }
    if (!hex) {
        return false;
    }
    char* endptr = nullptr;
    unsigned long parsed = strtoul(hex, &endptr, 16);
    if (endptr == hex) {
        return false;
    }
    *outMask = static_cast<uint32_t>(parsed);
    return true;
}

bool setFodGestureEnabled(bool enabled) {
    // Preserve other gesture bits (e.g. DT2W) when updating FOD enable bit.
    uint32_t mask = 0;
    if (!readGestureMask(&mask)) {
        ALOGE("Failed to read %s; refusing to overwrite gesture mask", kGestureControlPath);
        return false;
    }
    if (enabled) {
        mask |= (kGestureMasterBit | kGestureFodBit);
    } else {
        mask &= ~kGestureFodBit;
        if ((mask & ~kGestureMasterBit) == 0) {
            mask = 0;
        }
    }

    int fd = open(kGestureControlPath, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("Failed to open %s: %s", kGestureControlPath, strerror(errno));
        return false;
    }
    // 4-byte little-endian bitmask for goodix_core_gt9916 gesture_control_store:
    // bit 31 (0x80000000) = master enable, bit 24 (0x01000000) = FOD enable.
    const uint8_t buf[4] = {
            static_cast<uint8_t>(mask & 0xFFu),
            static_cast<uint8_t>((mask >> 8) & 0xFFu),
            static_cast<uint8_t>((mask >> 16) & 0xFFu),
            static_cast<uint8_t>((mask >> 24) & 0xFFu),
    };
    ssize_t written = write(fd, buf, sizeof(buf));
    close(fd);
    if (written != sizeof(buf)) {
        ALOGE("Failed to write %s (enabled=%d, mask=0x%08x): %s", kGestureControlPath, enabled,
              mask, strerror(errno));
        return false;
    }
    return true;
}

class UdfpsSubHal : public ISensorsSubHal {
  public:
    UdfpsSubHal() {
        mSensorInfo.sensorHandle = kUdfpsSensorHandle;
        mSensorInfo.name = "Mvenus Screen-Off UDFPS";
        mSensorInfo.vendor = "Meizu";
        mSensorInfo.version = 1;
        mSensorInfo.type = static_cast<SensorType>(
                static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + 1);
        mSensorInfo.typeAsString = "org.lineageos.sensor.udfps.long_press";
        mSensorInfo.maxRange = 2780.0f;
        mSensorInfo.resolution = 1.0f;
        mSensorInfo.power = 0.1f;
        mSensorInfo.minDelay = -1;
        mSensorInfo.fifoReservedEventCount = 0;
        mSensorInfo.fifoMaxEventCount = 0;
        mSensorInfo.requiredPermission = "";
        mSensorInfo.maxDelay = 0;
        mSensorInfo.flags =
                static_cast<uint32_t>(SensorFlagBits::ONE_SHOT_MODE) |
                static_cast<uint32_t>(SensorFlagBits::WAKE_UP);
    }

    ~UdfpsSubHal() override {
        mStopThread.store(true);
        wakeReader();
        if (mReaderThread.joinable()) {
            mReaderThread.join();
        }
        if (mWakeFd >= 0) {
            close(mWakeFd);
            mWakeFd = -1;
        }
        setFodGestureEnabled(false);
    }

    Return<void> getSensorsList_2_1(getSensorsList_2_1_cb _hidl_cb) override {
        std::vector<SensorInfo> sensors = {mSensorInfo};
        _hidl_cb(sensors);
        return Void();
    }

    Return<Result> setOperationMode(OperationMode mode) override {
        return mode == OperationMode::NORMAL ? Result::OK : Result::BAD_VALUE;
    }

    Return<Result> activate(int32_t sensorHandle, bool enabled) override {
        if (sensorHandle != kUdfpsSensorHandle) {
            return Result::BAD_VALUE;
        }
        std::lock_guard<std::mutex> lock(mLock);
        // Keep FOD gesture armed across deactivate(false) on wake-up so
        // goodix_ts_suspend() sees kGestureFodBit already set before
        // DozeSensors calls activate(true) after screen-off.
        if (enabled && !setFodGestureEnabled(true)) {
            return Result::INVALID_OPERATION;
        }
        mEnabled.store(enabled);
        wakeReader();
        ALOGI("Screen-off UDFPS sensor %s", enabled ? "enabled" : "disabled");
        return Result::OK;
    }

    Return<Result> batch(int32_t sensorHandle, int64_t /* samplingPeriodNs */,
                         int64_t /* maxReportLatencyNs */) override {
        return sensorHandle == kUdfpsSensorHandle ? Result::OK : Result::BAD_VALUE;
    }

    Return<Result> flush(int32_t sensorHandle) override {
        if (sensorHandle != kUdfpsSensorHandle) {
            return Result::BAD_VALUE;
        }
        // One-shot sensors do not support flush.
        return Result::BAD_VALUE;
    }

    Return<Result> injectSensorData_2_1(const Event& /* event */) override {
        return Result::INVALID_OPERATION;
    }

    Return<void> registerDirectChannel(const SharedMemInfo& /* mem */,
                                       registerDirectChannel_cb _hidl_cb) override {
        _hidl_cb(Result::INVALID_OPERATION, -1);
        return Void();
    }

    Return<Result> unregisterDirectChannel(int32_t /* channelHandle */) override {
        return Result::INVALID_OPERATION;
    }

    Return<void> configDirectReport(int32_t /* sensorHandle */, int32_t /* channelHandle */,
                                    RateLevel /* rate */,
                                    configDirectReport_cb _hidl_cb) override {
        _hidl_cb(Result::INVALID_OPERATION, 0);
        return Void();
    }

    Return<void> debug(const hidl_handle& /* fd */, const hidl_vec<hidl_string>& /* args */) override {
        return Void();
    }

    const std::string getName() override { return "MvenusUdfpsSubHal"; }

    Return<Result> initialize(const sp<IHalProxyCallback>& halProxyCallback) override {
        std::lock_guard<std::mutex> lock(mLock);
        mCallback = halProxyCallback;
        mEnabled.store(false);

        if (mWakeFd < 0) {
            mWakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            if (mWakeFd < 0) {
                ALOGE("Failed to create eventfd: %s", strerror(errno));
                return Result::INVALID_OPERATION;
            }
        }
        // Goodix samples the FOD mask at suspend, which can precede the
        // first DozeSensors subscription after boot. Arm the hardware now,
        // but keep event delivery gated by activate() and the one-shot flag.
        if (!setFodGestureEnabled(true)) {
            ALOGW("Goodix gesture not ready at initialization, retrying on activation");
        }
        if (!mReaderThread.joinable()) {
            mStopThread.store(false);
            mReaderThread = std::thread(&UdfpsSubHal::readerLoop, this);
        }
        wakeReader();
        return Result::OK;
    }

  private:
    void wakeReader() {
        if (mWakeFd >= 0) {
            uint64_t val = 1;
            ssize_t ret = write(mWakeFd, &val, sizeof(val));
            (void)ret;
        }
    }

    void drainWakeFd() {
        uint64_t val = 0;
        while (read(mWakeFd, &val, sizeof(val)) == sizeof(val)) {
        }
    }

    static int readSlot0Axis(int fd, int axis) {
        int32_t req[2] = {axis, 0};
        return ioctl(fd, EVIOCGMTSLOTS(sizeof(req)), req) == 0 ? req[1] : -1;
    }

    static bool syncTouchState(int fd, float scaleX, float scaleY, int* mtSlot, float* touchX,
                               float* touchY) {
        struct input_absinfo slotInfo = {};
        *mtSlot = (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slotInfo) == 0) ? slotInfo.value : 0;

        int rawX = readSlot0Axis(fd, ABS_MT_POSITION_X);
        if (rawX >= 0) {
            float px = static_cast<float>(rawX) * scaleX;
            if (std::fabs(px - kUdfpsCenterX) <= kUdfpsMaxOffset) {
                *touchX = px;
            }
        }
        int rawY = readSlot0Axis(fd, ABS_MT_POSITION_Y);
        if (rawY >= 0) {
            float py = static_cast<float>(rawY) * scaleY;
            if (std::fabs(py - kUdfpsCenterY) <= kUdfpsMaxOffset) {
                *touchY = py;
            }
        }

        uint8_t keys[(KEY_CNT + 7) / 8] = {};
        if (ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) < 0) {
            ALOGW("Cannot read FOD key state: %s", strerror(errno));
            return false;
        }
        return (keys[kKeyFodDown / 8] & (1u << (kKeyFodDown % 8))) != 0;
    }

    void readerLoop() {
        int inputFd = -1;
        std::string cachedTouchPath;
        float scaleX = 1.0f;
        float scaleY = 1.0f;
        float touchX = kUdfpsCenterX;
        float touchY = kUdfpsCenterY;
        int mtSlot = 0;
        bool syncDropped = false;
        bool reportedDown = false;

        while (!mStopThread.load()) {
            // Observe UP before closing so rearming the one-shot sensor
            // during the same hold cannot generate a second trigger.
            if (!mEnabled.load() && !reportedDown) {
                if (inputFd >= 0) {
                    close(inputFd);
                    inputFd = -1;
                }
                touchX = kUdfpsCenterX;
                touchY = kUdfpsCenterY;
                mtSlot = 0;
                syncDropped = false;

                struct pollfd wakePfd = {mWakeFd, POLLIN, 0};
                int ret = poll(&wakePfd, 1, -1);
                if (ret > 0 && (wakePfd.revents & POLLIN)) {
                    drainWakeFd();
                }
                continue;
            }

            if (inputFd < 0) {
                inputFd = openTouchInputDevice(&cachedTouchPath);
                if (inputFd < 0) {
                    // Retry if main_touch has not finished probing yet.
                    struct pollfd wakePfd = {mWakeFd, POLLIN, 0};
                    int ret = poll(&wakePfd, 1, 1000);
                    if (ret > 0 && (wakePfd.revents & POLLIN)) {
                        drainWakeFd();
                    }
                    continue;
                }
                struct input_absinfo absX = {};
                struct input_absinfo absY = {};
                scaleX = (ioctl(inputFd, EVIOCGABS(ABS_MT_POSITION_X), &absX) == 0 &&
                          absX.maximum > 0)
                                 ? (kDisplayWidth / static_cast<float>(absX.maximum))
                                 : 1.0f;
                scaleY = (ioctl(inputFd, EVIOCGABS(ABS_MT_POSITION_Y), &absY) == 0 &&
                          absY.maximum > 0)
                                 ? (kDisplayHeight / static_cast<float>(absY.maximum))
                                 : 1.0f;
                touchX = kUdfpsCenterX;
                touchY = kUdfpsCenterY;
                syncDropped = false;
                // Doze can arm us after Goodix has already sent DOWN. evdev
                // won't replay it on open. Sample once, not on every poll.
                if (syncTouchState(inputFd, scaleX, scaleY, &mtSlot, &touchX, &touchY) &&
                    mEnabled.exchange(false)) {
                    reportedDown = true;
                    ALOGI("FOD already held at screen-off activation");
                    postUdfpsTriggerEvent(touchX, touchY);
                }
            }

            struct pollfd pfds[2] = {
                    {mWakeFd, POLLIN, 0},
                    {inputFd, POLLIN, 0},
            };
            int ret = poll(pfds, 2, -1);
            if (ret < 0) {
                if (errno == EINTR) {
                    continue;
                }
                ALOGE("poll() failed: %s", strerror(errno));
                reportedDown = false;
                close(inputFd);
                inputFd = -1;
                continue;
            }

            if (pfds[0].revents & POLLIN) {
                drainWakeFd();
            }

            if (pfds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                ALOGW("Touch input device closed/error (revents=0x%x), will reopen",
                      pfds[1].revents);
                close(inputFd);
                inputFd = -1;
                cachedTouchPath.clear();
                reportedDown = false;
                continue;
            }

            if (!(pfds[1].revents & POLLIN)) {
                continue;
            }

            struct input_event ev;
            while (read(inputFd, &ev, sizeof(ev)) == sizeof(ev)) {
                if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                    ALOGW("evdev SYN_DROPPED on %s, waiting for SYN_REPORT to resync",
                          kTouchDeviceName);
                    syncDropped = true;
                    continue;
                }
                if (syncDropped) {
                    if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                        syncDropped = false;
                        bool isDown =
                                syncTouchState(inputFd, scaleX, scaleY, &mtSlot, &touchX, &touchY);
                        if (!isDown) {
                            reportedDown = false;
                            if (!mEnabled.load()) break;
                        } else if (!reportedDown && mEnabled.exchange(false)) {
                            reportedDown = true;
                            postUdfpsTriggerEvent(touchX, touchY);
                            break;
                        }
                    }
                    continue;
                }
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_SLOT) {
                        mtSlot = ev.value;
                    } else if (mtSlot == 0 && ev.code == ABS_MT_POSITION_X) {
                        float px = static_cast<float>(ev.value) * scaleX;
                        if (std::fabs(px - kUdfpsCenterX) <= kUdfpsMaxOffset) {
                            touchX = px;
                        }
                    } else if (mtSlot == 0 && ev.code == ABS_MT_POSITION_Y) {
                        float py = static_cast<float>(ev.value) * scaleY;
                        if (std::fabs(py - kUdfpsCenterY) <= kUdfpsMaxOffset) {
                            touchY = py;
                        }
                    }
                } else if (ev.type == EV_KEY && ev.code == kKeyFodDown) {
                    if (ev.value == 0) {
                        reportedDown = false;
                        if (!mEnabled.load()) break;
                    } else if (ev.value == 1 && !reportedDown && mEnabled.exchange(false)) {
                        reportedDown = true;
                        postUdfpsTriggerEvent(touchX, touchY);
                        break;
                    }
                }
            }
        }

        if (inputFd >= 0) {
            close(inputFd);
        }
    }

    void postUdfpsTriggerEvent(float x, float y) {
        sp<IHalProxyCallback> cb;
        {
            std::lock_guard<std::mutex> lock(mLock);
            cb = mCallback;
        }
        if (!cb) {
            return;
        }

        Event event = {};
        event.sensorHandle = kUdfpsSensorHandle;
        event.sensorType = mSensorInfo.type;
        event.timestamp = android::elapsedRealtimeNano();
        event.u.data[0] = x;
        event.u.data[1] = y;
        event.u.data[2] = 0.0f;
        event.u.data[3] = 10.0f;
        event.u.data[4] = 10.0f;

        ALOGI("FOD-DOWN detected on screen-off, posting UDFPS trigger event (%.0f, %.0f)", x, y);
        std::vector<Event> events = {event};
        cb->postEvents(events, cb->createScopedWakelock(true));
    }

    SensorInfo mSensorInfo{};
    std::mutex mLock;
    sp<IHalProxyCallback> mCallback;
    std::atomic<bool> mEnabled{false};
    std::atomic<bool> mStopThread{false};
    int mWakeFd{-1};
    std::thread mReaderThread;
};

}  // namespace

__attribute__((visibility("default"))) extern "C" ISensorsSubHal* sensorsHalGetSubHal_2_1(
        uint32_t* version) {
    static const auto subHal = ::android::sp<UdfpsSubHal>::make();
    *version = SUB_HAL_2_1_VERSION;
    return subHal.get();
}
