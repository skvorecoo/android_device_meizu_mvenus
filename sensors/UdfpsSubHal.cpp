/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <V2_1/SubHal.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <log/log.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utils/SystemClock.h>

#include <atomic>
#include <chrono>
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
constexpr int32_t kDoubleTapSensorHandle = 2;
constexpr const char* kTouchDeviceName = "main_touch";
constexpr const char* kFodEnablePath = "/sys/devices/platform/main_touch.0/gesture/fod_en";
constexpr const char* kDoubleTapEnablePath = "/sys/devices/platform/main_touch.0/gesture/double_en";
constexpr const char* kPowerModePath = "/sys/kernel/display_drivers/power_mode";
constexpr const char* kAodLightModePath = "/sys/kernel/display_drivers/aod_light_mode";
constexpr const char* kBacklightPath = "/sys/class/backlight/panel0-backlight/brightness";
constexpr uint16_t kKeyDoubleTap = KEY_NEXT_FAVORITE;  // 0x270 from goodix_core_gt9916
constexpr uint16_t kKeyFodDown = KEY_PAUSE_RECORD;     // 0x272 from goodix_core_gt9916
constexpr int kAodBrightBacklightThreshold = 600;
constexpr int kAodDarkBacklightThreshold = 450;
constexpr int kAodSyncSettleMs = 50;
constexpr int64_t kFodTapMaxDurationUs = 250000;
constexpr int64_t kFodDoubleTapMinIntervalUs = 40000;
constexpr int64_t kFodDoubleTapMaxIntervalUs = 400000;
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

bool readIntSysfs(const char* path, int* outVal) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    char buf[32] = {0};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return false;
    }
    char* endptr = nullptr;
    long parsed = strtol(buf, &endptr, 10);
    if (endptr == buf) {
        return false;
    }
    *outVal = static_cast<int>(parsed);
    return true;
}

bool setGestureNodeEnabled(const char* path, bool enabled) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("Failed to open %s: %s", path, strerror(errno));
        return false;
    }
    const char val = enabled ? '1' : '0';
    ssize_t written = write(fd, &val, sizeof(val));
    close(fd);
    if (written != sizeof(val)) {
        ALOGE("Failed to write %s (enabled=%d): %s", path, enabled, strerror(errno));
        return false;
    }
    return true;
}

// After OFF -> LP1 or LP2 -> LP1 -> LP2 (ambient brightness update), msm_drm
// sets enter_aod_mode=1 and blocks Reg51H writes, so AOD brightness can only
// be switched via aod_light_mode (0=dark ~10 nit, 1=bright ~48 nit).
// Returns true while the panel is in LP1/LP2.
bool syncAodLightModeIfNeeded(int* lastAodMode, bool force) {
    int powerMode = 0;
    if (!readIntSysfs(kPowerModePath, &powerMode) || (powerMode != 1 && powerMode != 2)) {
        *lastAodMode = -1;
        return false;
    }
    int bl = 0;
    bool hasBl = readIntSysfs(kBacklightPath, &bl);
    int desiredMode = 0;
    if (hasBl) {
        if (*lastAodMode == 1) {
            desiredMode = (bl <= kAodDarkBacklightThreshold) ? 0 : 1;
        } else {
            desiredMode = (bl >= kAodBrightBacklightThreshold) ? 1 : 0;
        }
    }
    if (!force && desiredMode == *lastAodMode) {
        return true;
    }
    const char modeChar = desiredMode == 1 ? '1' : '0';
    int fd = open(kAodLightModePath, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return true;
    }
    ssize_t ret = write(fd, &modeChar, sizeof(modeChar));
    close(fd);
    if (ret == sizeof(modeChar)) {
        *lastAodMode = desiredMode;
        ALOGI("Synced aod_light_mode=%c (power_mode=%d, bl=%d)", modeChar, powerMode, bl);
    }
    return true;
}

int openUeventSocket() {
    int fd = socket(PF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) {
        ALOGW("Failed to open uevent socket: %s", strerror(errno));
        return -1;
    }
    struct sockaddr_nl addr = {};
    addr.nl_family = AF_NETLINK;
    addr.nl_groups = 1;
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ALOGW("Failed to bind uevent socket: %s", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

void setBacklightWatch(int inotifyFd, int* watchFd, bool enable) {
    if (inotifyFd < 0) {
        return;
    }
    if (enable) {
        if (*watchFd < 0) {
            *watchFd = inotify_add_watch(inotifyFd, kBacklightPath, IN_MODIFY);
            if (*watchFd < 0) {
                ALOGW("Failed to watch %s: %s", kBacklightPath, strerror(errno));
            }
        }
    } else if (*watchFd >= 0) {
        inotify_rm_watch(inotifyFd, *watchFd);
        *watchFd = -1;
    }
}

void drainInotifyFd(int fd) {
    char buf[512];
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
}

class UdfpsSubHal : public ISensorsSubHal {
  public:
    UdfpsSubHal() {
        mUdfpsSensorInfo.sensorHandle = kUdfpsSensorHandle;
        mUdfpsSensorInfo.name = "Mvenus Screen-Off UDFPS";
        mUdfpsSensorInfo.vendor = "Meizu";
        mUdfpsSensorInfo.version = 1;
        mUdfpsSensorInfo.type = static_cast<SensorType>(
                static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + 1);
        mUdfpsSensorInfo.typeAsString = "org.lineageos.sensor.udfps.long_press";
        mUdfpsSensorInfo.maxRange = 2780.0f;
        mUdfpsSensorInfo.resolution = 1.0f;
        mUdfpsSensorInfo.power = 0.1f;
        mUdfpsSensorInfo.minDelay = -1;
        mUdfpsSensorInfo.fifoReservedEventCount = 0;
        mUdfpsSensorInfo.fifoMaxEventCount = 0;
        mUdfpsSensorInfo.requiredPermission = "";
        mUdfpsSensorInfo.maxDelay = 0;
        mUdfpsSensorInfo.flags =
                static_cast<uint32_t>(SensorFlagBits::ONE_SHOT_MODE) |
                static_cast<uint32_t>(SensorFlagBits::WAKE_UP);

        mDoubleTapSensorInfo.sensorHandle = kDoubleTapSensorHandle;
        mDoubleTapSensorInfo.name = "Mvenus Double Tap";
        mDoubleTapSensorInfo.vendor = "Meizu";
        mDoubleTapSensorInfo.version = 1;
        mDoubleTapSensorInfo.type = static_cast<SensorType>(
                static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + 2);
        mDoubleTapSensorInfo.typeAsString = "org.lineageos.sensor.double_tap";
        mDoubleTapSensorInfo.maxRange = 1.0f;
        mDoubleTapSensorInfo.resolution = 1.0f;
        mDoubleTapSensorInfo.power = 0.1f;
        mDoubleTapSensorInfo.minDelay = -1;
        mDoubleTapSensorInfo.fifoReservedEventCount = 0;
        mDoubleTapSensorInfo.fifoMaxEventCount = 0;
        mDoubleTapSensorInfo.requiredPermission = "";
        mDoubleTapSensorInfo.maxDelay = 0;
        mDoubleTapSensorInfo.flags =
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
        setGestureNodeEnabled(kFodEnablePath, false);
        setGestureNodeEnabled(kDoubleTapEnablePath, false);
    }

    Return<void> getSensorsList_2_1(getSensorsList_2_1_cb _hidl_cb) override {
        std::vector<SensorInfo> sensors = {mUdfpsSensorInfo, mDoubleTapSensorInfo};
        _hidl_cb(sensors);
        return Void();
    }

    Return<Result> setOperationMode(OperationMode mode) override {
        return mode == OperationMode::NORMAL ? Result::OK : Result::BAD_VALUE;
    }

    Return<Result> activate(int32_t sensorHandle, bool enabled) override {
        if (sensorHandle != kUdfpsSensorHandle && sensorHandle != kDoubleTapSensorHandle) {
            return Result::BAD_VALUE;
        }
        std::lock_guard<std::mutex> lock(mLock);
        // Keep gesture bits armed across deactivate(false) on wake-up so
        // goodix_panel_notifier_callback() sees them already set on suspend
        // before DozeSensors calls activate(true) after screen-off.
        if (sensorHandle == kUdfpsSensorHandle) {
            if (enabled && !setGestureNodeEnabled(kFodEnablePath, true)) {
                return Result::INVALID_OPERATION;
            }
            if (enabled) {
                mNeedUdfpsSync.store(true);
            }
            mUdfpsEnabled.store(enabled);
            ALOGI("Screen-off UDFPS sensor %s", enabled ? "enabled" : "disabled");
        } else {
            if (enabled && !setGestureNodeEnabled(kDoubleTapEnablePath, true)) {
                return Result::INVALID_OPERATION;
            }
            mDoubleTapEnabled.store(enabled);
            ALOGI("Double-tap sensor %s", enabled ? "enabled" : "disabled");
        }
        wakeReader();
        return Result::OK;
    }

    Return<Result> batch(int32_t sensorHandle, int64_t /* samplingPeriodNs */,
                         int64_t /* maxReportLatencyNs */) override {
        return (sensorHandle == kUdfpsSensorHandle || sensorHandle == kDoubleTapSensorHandle)
                       ? Result::OK
                       : Result::BAD_VALUE;
    }

    Return<Result> flush(int32_t sensorHandle) override {
        if (sensorHandle != kUdfpsSensorHandle && sensorHandle != kDoubleTapSensorHandle) {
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
        mUdfpsEnabled.store(false);
        mDoubleTapEnabled.store(false);
        mNeedUdfpsSync.store(false);

        if (mWakeFd < 0) {
            mWakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            if (mWakeFd < 0) {
                ALOGE("Failed to create eventfd: %s", strerror(errno));
                return Result::INVALID_OPERATION;
            }
        }
        // Goodix samples gesture_type at suspend, which can precede the first
        // DozeSensors subscription after boot. Arm FOD and double-tap now,
        // keeping event delivery strictly gated by activate().
        if (!setGestureNodeEnabled(kFodEnablePath, true) ||
            !setGestureNodeEnabled(kDoubleTapEnablePath, true)) {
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
        int ueventFd = openUeventSocket();
        int inotifyFd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (inotifyFd < 0) {
            ALOGW("Failed to open inotify fd: %s", strerror(errno));
        }
        int backlightWd = -1;
        std::string cachedTouchPath;
        float scaleX = 1.0f;
        float scaleY = 1.0f;
        float touchX = kUdfpsCenterX;
        float touchY = kUdfpsCenterY;
        int mtSlot = 0;
        bool syncDropped = false;
        bool reportedDown = false;
        int lastAodMode = -1;
        bool aodSyncPending = false;
        std::chrono::steady_clock::time_point aodSyncDue{};
        int64_t fodTapDownUs = -1;
        int64_t fodLastTapUs = -1;

        auto pollTimeoutMs = [&]() -> int {
            if (!aodSyncPending) {
                return -1;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= aodSyncDue) {
                return 0;
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    aodSyncDue - now)
                                    .count();
            return static_cast<int>(ms > 0 ? ms : 1);
        };

        auto flushPendingAodSync = [&]() {
            if (aodSyncPending && std::chrono::steady_clock::now() >= aodSyncDue) {
                aodSyncPending = false;
                setBacklightWatch(inotifyFd, &backlightWd,
                                  syncAodLightModeIfNeeded(&lastAodMode, /*force=*/false));
            }
        };

        // Pick up AOD state if sensors HAL restarts while already in LP1/LP2.
        setBacklightWatch(inotifyFd, &backlightWd,
                          syncAodLightModeIfNeeded(&lastAodMode, /*force=*/false));

        while (!mStopThread.load()) {
            flushPendingAodSync();
            const bool anyActive =
                    mUdfpsEnabled.load() || reportedDown || mDoubleTapEnabled.load();
            if (!mDoubleTapEnabled.load()) {
                fodTapDownUs = -1;
                fodLastTapUs = -1;
            }
            // Observe FOD UP before closing so rearming the one-shot UDFPS
            // sensor during the same hold cannot generate a second trigger.
            if (!anyActive) {
                if (inputFd >= 0) {
                    close(inputFd);
                    inputFd = -1;
                }
                touchX = kUdfpsCenterX;
                touchY = kUdfpsCenterY;
                mtSlot = 0;
                syncDropped = false;
                fodTapDownUs = -1;
                fodLastTapUs = -1;

                struct pollfd pfds[3] = {
                        {mWakeFd, POLLIN, 0},
                        {ueventFd, POLLIN, 0},
                        {backlightWd >= 0 ? inotifyFd : -1, POLLIN, 0},
                };
                int ret = poll(pfds, 3, pollTimeoutMs());
                if (ret > 0 && (pfds[0].revents & POLLIN)) {
                    drainWakeFd();
                }
                if (ret > 0 && (pfds[1].revents & POLLIN)) {
                    if (drainUeventFd(ueventFd)) {
                        aodSyncPending = false;
                        setBacklightWatch(inotifyFd, &backlightWd,
                                          syncAodLightModeIfNeeded(&lastAodMode, /*force=*/true));
                    }
                }
                if (ret > 0 && (pfds[2].revents & POLLIN)) {
                    drainInotifyFd(inotifyFd);
                    aodSyncPending = true;
                    aodSyncDue = std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(kAodSyncSettleMs);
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
                mNeedUdfpsSync.store(true);
            }

            if (mNeedUdfpsSync.exchange(false) && mUdfpsEnabled.load() && !reportedDown) {
                // Doze can arm us after Goodix has already sent DOWN. evdev
                // won't replay it on open. Sample once per activation.
                if (syncTouchState(inputFd, scaleX, scaleY, &mtSlot, &touchX, &touchY) &&
                    mUdfpsEnabled.exchange(false)) {
                    reportedDown = true;
                    ALOGI("FOD already held at screen-off activation");
                    postUdfpsTriggerEvent(touchX, touchY);
                }
            }

            struct pollfd pfds[4] = {
                    {mWakeFd, POLLIN, 0},
                    {inputFd, POLLIN, 0},
                    {ueventFd, POLLIN, 0},
                    {backlightWd >= 0 ? inotifyFd : -1, POLLIN, 0},
            };
            int ret = poll(pfds, 4, pollTimeoutMs());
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
            if (ret == 0) {
                flushPendingAodSync();
                continue;
            }

            if (pfds[0].revents & POLLIN) {
                drainWakeFd();
            }

            if (pfds[2].revents & POLLIN) {
                if (drainUeventFd(ueventFd)) {
                    aodSyncPending = false;
                    setBacklightWatch(inotifyFd, &backlightWd,
                                      syncAodLightModeIfNeeded(&lastAodMode, /*force=*/true));
                }
            }

            if (pfds[3].revents & POLLIN) {
                drainInotifyFd(inotifyFd);
                aodSyncPending = true;
                aodSyncDue = std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(kAodSyncSettleMs);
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
                    fodTapDownUs = -1;
                    fodLastTapUs = -1;
                    continue;
                }
                if (syncDropped) {
                    if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                        syncDropped = false;
                        bool isDown =
                                syncTouchState(inputFd, scaleX, scaleY, &mtSlot, &touchX, &touchY);
                        if (!isDown) {
                            reportedDown = false;
                            if (!mUdfpsEnabled.load() && !mDoubleTapEnabled.load()) break;
                        } else if (!reportedDown && mUdfpsEnabled.exchange(false)) {
                            reportedDown = true;
                            postUdfpsTriggerEvent(touchX, touchY);
                            if (!mDoubleTapEnabled.load()) break;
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
                } else if (ev.type == EV_KEY && ev.code == kKeyDoubleTap) {
                    if (ev.value == 1 && mDoubleTapEnabled.exchange(false)) {
                        fodTapDownUs = -1;
                        fodLastTapUs = -1;
                        postDoubleTapEvent();
                        if (!mUdfpsEnabled.load() && !reportedDown) break;
                    }
                } else if (ev.type == EV_KEY && ev.code == kKeyFodDown) {
                    if (ev.value == 0) {
                        reportedDown = false;
                        if (mDoubleTapEnabled.load() && fodTapDownUs >= 0) {
                            const int64_t nowUs = static_cast<int64_t>(ev.time.tv_sec) * 1000000 +
                                                  ev.time.tv_usec;
                            const int64_t duration = nowUs - fodTapDownUs;
                            fodTapDownUs = -1;
                            if (duration >= 0 && duration <= kFodTapMaxDurationUs) {
                                const int64_t interval = nowUs - fodLastTapUs;
                                if (fodLastTapUs >= 0 && interval >= kFodDoubleTapMinIntervalUs &&
                                    interval <= kFodDoubleTapMaxIntervalUs) {
                                    fodLastTapUs = -1;
                                    if (mDoubleTapEnabled.exchange(false)) {
                                        postDoubleTapEvent();
                                    }
                                } else {
                                    fodLastTapUs = nowUs;
                                }
                            } else {
                                fodLastTapUs = -1;
                            }
                        }
                        if (!mUdfpsEnabled.load() && !mDoubleTapEnabled.load()) break;
                    } else if (ev.value == 1) {
                        if (!reportedDown && mUdfpsEnabled.exchange(false)) {
                            reportedDown = true;
                            fodTapDownUs = -1;
                            fodLastTapUs = -1;
                            postUdfpsTriggerEvent(touchX, touchY);
                            if (!mDoubleTapEnabled.load()) break;
                        } else if (mDoubleTapEnabled.load() && fodTapDownUs < 0) {
                            // In the FOD area Goodix reports contacts instead of
                            // KEY_NEXT_FAVORITE; synthesize double-tap when UDFPS
                            // is not armed for screen-off unlock.
                            fodTapDownUs = static_cast<int64_t>(ev.time.tv_sec) * 1000000 +
                                           ev.time.tv_usec;
                        }
                    }
                }
            }
        }

        if (inputFd >= 0) {
            close(inputFd);
        }
        if (ueventFd >= 0) {
            close(ueventFd);
        }
        if (inotifyFd >= 0) {
            close(inotifyFd);
        }
    }

    static bool drainUeventFd(int fd) {
        char buf[1024];
        bool lpChanged = false;
        while (true) {
            ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
            if (n <= 0) {
                break;
            }
            buf[n] = '\0';
            if (strstr(buf, "main_touch.0") != nullptr &&
                strncmp(buf, "change@", 7) == 0) {
                lpChanged = true;
            }
        }
        return lpChanged;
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
        event.sensorType = mUdfpsSensorInfo.type;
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

    void postDoubleTapEvent() {
        sp<IHalProxyCallback> cb;
        {
            std::lock_guard<std::mutex> lock(mLock);
            cb = mCallback;
        }
        if (!cb) {
            return;
        }

        Event event = {};
        event.sensorHandle = kDoubleTapSensorHandle;
        event.sensorType = mDoubleTapSensorInfo.type;
        event.timestamp = android::elapsedRealtimeNano();
        event.u.data[0] = 1.0f;

        ALOGI("Double-tap detected on screen-off, posting wake event");
        std::vector<Event> events = {event};
        cb->postEvents(events, cb->createScopedWakelock(true));
    }

    SensorInfo mUdfpsSensorInfo{};
    SensorInfo mDoubleTapSensorInfo{};
    std::mutex mLock;
    sp<IHalProxyCallback> mCallback;
    std::atomic<bool> mUdfpsEnabled{false};
    std::atomic<bool> mDoubleTapEnabled{false};
    std::atomic<bool> mNeedUdfpsSync{false};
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
