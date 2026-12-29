/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "mvenus-goodix"

#include "Session.h"

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>
#include <aidl/android/hardware/biometrics/fingerprint/AcquiredInfo.h>
#include <aidl/android/hardware/biometrics/fingerprint/Error.h>
#include <android-base/file.h>
#include <endian.h>
#include <log/log.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <thread>

namespace mvenus {
using fingerprint::AcquiredInfo;
using fingerprint::Error;
using fingerprint::ISessionCallback;
using fingerprint::PointerContext;
using namespace std::chrono_literals;

struct GoodixEvent {
    GoodixMessage type;
    int32_t value = 0;
    int32_t remaining = 0;
    uint64_t number = 0;
    std::array<int32_t, kMaxEnrollments> ids{};
    hw_auth_token_t token{};
};

namespace {
constexpr char kLhbm[] = "/sys/class/meizu/lcm/display/Lhbm";
constexpr char kPowerMode[] = "/sys/kernel/display_drivers/power_mode";
// Wait briefly for dsi_panel_set_nolp (LP1/LP2 -> ON) before asserting LHBM so
// msm_drm does not send DSI_CMD_SET_NOLP a second time on top of active LHBM
// and corrupt ILI7838E gamma/DEMURA state.
constexpr auto kAodExitRetryInterval = 10ms;
constexpr auto kAodExitTimeout = 80ms;
// A cold panel takes about 220 ms to wake. Goodix polls Lhbm_state for ~1 s.
constexpr auto kPanelWakeDelay = 200ms;
constexpr auto kPanelRetryInterval = 40ms;
constexpr auto kPanelWakeTimeout = 500ms;
constexpr auto kAodEarlyUpTimeout = 600ms;
// A synthetic DOWN can outlive a touch Goodix discarded before authentication.
// On mvenus START normally follows the LHBM write by 30-39 ms.
constexpr auto kSyntheticStartTimeout = 200ms;
constexpr auto kStaleSyntheticGuard = 3500ms;
constexpr auto kAodReleaseTimeout = 1500ms;
constexpr auto kAodCaptureTimeout = 5000ms;
constexpr auto kCancelTimeout = 2000ms;
constexpr int32_t kVendorBase = 1000;
constexpr int32_t kCaptureStarted = 1002;
constexpr int32_t kGoodixFingerUp = 1003;

// Goodix calls notify synchronously from several device methods, and also from
// its worker. Copy the payload before returning and never call Binder on that
// stack or hold the queue lock while delivering a callback.
class CallbackQueue {
  public:
    CallbackQueue() : mWorker([this] { run(); }) {}
    ~CallbackQueue() {
        {
            std::lock_guard lock(mLock);
            mStopped = true;
        }
        mReady.notify_one();
        mWorker.join();
    }

    void post(std::function<void()> callback) {
        {
            std::lock_guard lock(mLock);
            mCallbacks.push_back(std::move(callback));
        }
        mReady.notify_one();
    }

  private:
    void run() {
        std::unique_lock lock(mLock);
        while (true) {
            mReady.wait(lock, [this] { return mStopped || !mCallbacks.empty(); });
            if (mStopped) return;
            auto callback = std::move(mCallbacks.front());
            mCallbacks.pop_front();
            lock.unlock();
            callback();
            lock.lock();
        }
    }

    std::mutex mLock;
    std::condition_variable mReady;
    std::deque<std::function<void()>> mCallbacks;
    bool mStopped = false;
    std::thread mWorker;
};

CallbackQueue& callbacks() {
    static CallbackQueue queue;
    return queue;
}

// Single reusable timer thread for delayed AOD LHBM release so early pointer-ups
// never spawn detached threads.
class LhbmTimer {
  public:
    LhbmTimer() : mWorker([this] { run(); }) {}
    ~LhbmTimer() {
        {
            std::lock_guard lock(mLock);
            mStopped = true;
        }
        mCv.notify_one();
        mWorker.join();
    }

    void schedule(std::function<void()> task, std::chrono::steady_clock::time_point deadline) {
        {
            std::lock_guard lock(mLock);
            mPendingTask = std::move(task);
            mDeadline = deadline;
            mHasTask = true;
        }
        mCv.notify_one();
    }

  private:
    void run() {
        std::unique_lock lock(mLock);
        while (true) {
            if (!mHasTask) {
                mCv.wait(lock, [this] { return mStopped || mHasTask; });
            } else {
                // A pointer-up can replace the watchdog with an earlier deadline.
                const auto deadline = mDeadline;
                mCv.wait_until(lock, deadline);
            }
            if (mStopped) return;
            if (mHasTask && std::chrono::steady_clock::now() >= mDeadline) {
                auto task = std::move(mPendingTask);
                mHasTask = false;
                lock.unlock();
                task();
                lock.lock();
            }
        }
    }

    std::mutex mLock;
    std::condition_variable mCv;
    std::function<void()> mPendingTask;
    std::chrono::steady_clock::time_point mDeadline{};
    bool mHasTask = false;
    bool mStopped = false;
    std::thread mWorker;
};

LhbmTimer& lhbmTimer() {
    static LhbmTimer timer;
    return timer;
}

LhbmTimer& cancelTimer() {
    static LhbmTimer timer;
    return timer;
}

std::mutex gTargetLock;
std::weak_ptr<Session> gNotifyTarget;

class Cancellation final : public aidl::android::hardware::biometrics::common::BnCancellationSignal {
  public:
    Cancellation(std::weak_ptr<Session> session, uint64_t number)
        : mSession(std::move(session)), mOperation(number) {}

    ScopedAStatus cancel() override {
        auto session = mSession.lock();
        return session ? session->cancel(mOperation) : ScopedAStatus::ok();
    }

  private:
    std::weak_ptr<Session> mSession;
    uint64_t mOperation;
};

template <typename T>
T readValue(const void* data, size_t offset) {
    T value;
    memcpy(&value, static_cast<const uint8_t*>(data) + offset, sizeof(value));
    return value;
}

HardwareAuthToken toAidlToken(const hw_auth_token_t& token) {
    HardwareAuthToken out;
    out.challenge = static_cast<int64_t>(token.challenge);
    out.userId = static_cast<int64_t>(token.user_id);
    out.authenticatorId = static_cast<int64_t>(token.authenticator_id);
    out.authenticatorType =
            static_cast<decltype(out.authenticatorType)>(be32toh(token.authenticator_type));
    out.timestamp.milliSeconds = static_cast<int64_t>(be64toh(token.timestamp));
    out.mac.assign(std::begin(token.hmac), std::end(token.hmac));
    return out;
}

hw_auth_token_t toGoodixToken(const HardwareAuthToken& token) {
    hw_auth_token_t out{};
    out.version = HW_AUTH_TOKEN_VERSION;
    out.challenge = static_cast<uint64_t>(token.challenge);
    out.user_id = static_cast<uint64_t>(token.userId);
    out.authenticator_id = static_cast<uint64_t>(token.authenticatorId);
    out.authenticator_type = htobe32(static_cast<uint32_t>(token.authenticatorType));
    out.timestamp = htobe64(static_cast<uint64_t>(token.timestamp.milliSeconds));
    memcpy(out.hmac, token.mac.data(), sizeof(out.hmac));
    return out;
}

bool validAuthResult(const hw_auth_token_t& token, uint64_t operationId) {
    return token.version == HW_AUTH_TOKEN_VERSION && token.challenge == operationId &&
           be32toh(token.authenticator_type) == HW_AUTH_FINGERPRINT &&
           std::any_of(std::begin(token.hmac), std::end(token.hmac),
                       [](uint8_t byte) { return byte != 0; });
}
}  // namespace

Session::Session(GoodixDevice* device, std::shared_ptr<ISessionCallback> callback)
    : mDevice(device), mCallback(std::move(callback)) {}

Session::~Session() {
    if (mDevice && (mOperation == Operation::Enroll || mOperation == Operation::Authenticate)) {
        mDevice->cancel(mDevice);
    }
    setLhbm(false);
}

binder_status_t Session::linkClientDeath() {
    auto binder = mCallback->asBinder();
    if (!AIBinder_isRemote(binder.get())) return STATUS_OK;
    mDeathRecipient.set(AIBinder_DeathRecipient_new([](void* cookie) {
        auto weak = *static_cast<std::weak_ptr<Session>*>(cookie);
        callbacks().post([weak] {
            if (auto session = weak.lock()) session->clientDied();
        });
    }));
    AIBinder_DeathRecipient_setOnUnlinked(mDeathRecipient.get(), [](void* cookie) {
        delete static_cast<std::weak_ptr<Session>*>(cookie);
    });
    return AIBinder_linkToDeath(binder.get(), mDeathRecipient.get(),
                                new std::weak_ptr<Session>(ref<Session>()));
}

void Session::clientDied() {
    std::lock_guard lock(mLock);
    mClientDead = true;
    if (mOperation == Operation::Idle) {
        finish();
    } else if (mOperation == Operation::Enroll || mOperation == Operation::Authenticate) {
        if (const int result = cancelCapture(); result != 0) {
            ALOGE("Cancel after client death failed: %d", result);
        }
    }
}

void Session::setNotifyTarget(const std::shared_ptr<Session>& session) {
    std::lock_guard lock(gTargetLock);
    gNotifyTarget = session;
}

void Session::clearNotifyTargetIf(const Session* expected) {
    std::lock_guard lock(gTargetLock);
    if (auto current = gNotifyTarget.lock(); current.get() == expected) {
        gNotifyTarget.reset();
    }
}

void Session::notify(const void* message, void*) {
    if (!message) return;
    GoodixEvent event{readValue<GoodixMessage>(message, 0)};
    switch (event.type) {
        case GoodixMessage::Error:
        case GoodixMessage::Acquired:
        case GoodixMessage::Lockout:
            event.value = readValue<int32_t>(message, 8);
            break;
        case GoodixMessage::Enrolling:
            event.value = readValue<int32_t>(message, 8);
            event.remaining = readValue<int32_t>(message, 12);
            break;
        case GoodixMessage::Authenticated:
            event.value = readValue<int32_t>(message, 8);
            if (event.value != 0) event.token = readValue<hw_auth_token_t>(message, 12);
            break;
        case GoodixMessage::Enumerated:
        case GoodixMessage::Removed:
            event.ids = readValue<decltype(event.ids)>(message, 8);
            break;
        case GoodixMessage::ChallengeGenerated:
        case GoodixMessage::ChallengeRevoked:
        case GoodixMessage::AuthenticatorIdInvalidated:
            event.number = readValue<uint64_t>(message, 8);
            break;
        case GoodixMessage::AuthenticatorId:
            // This method also returns the ID directly.
            return;
        default:
            return;
    }
    std::lock_guard lock(gTargetLock);
    auto session = gNotifyTarget.lock();
    if (!session) return;
    const uint64_t number = session->mOperationNumber.load();
    callbacks().post([target = gNotifyTarget, event, number] {
        if (auto session = target.lock()) session->handleEvent(event, number);
    });
}

bool Session::canStart() const {
    return mDevice && !mClosed && !mClientDead && mOperation == Operation::Idle;
}

void Session::start(Operation operation) {
    ++mOperationNumber;
    mOperation = operation;
}

void Session::finish() {
    setLhbm(false);
    mOperation = Operation::Idle;
    if (mClientDead) mClosed = true;
}

void Session::reportStartError(int result) {
    if (result == 0) return;
    ALOGE("Goodix operation failed to start: %d", result);
    finish();
    callbacks().post([callback = mCallback] { callback->onError(Error::UNABLE_TO_PROCESS, 0); });
}

void Session::makeCancellation(std::shared_ptr<ICancellationSignal>* out) {
    *out = ndk::SharedRefBase::make<Cancellation>(ref<Session>(), mOperationNumber.load());
}

ScopedAStatus Session::generateChallenge() {
    std::lock_guard lock(mLock);
    if (!canStart()) {
        ALOGW("Ignoring generateChallenge in invalid session state");
        return ScopedAStatus::ok();
    }
    start(Operation::Generate);
    reportStartError(mDevice->generateChallenge(mDevice));
    return ScopedAStatus::ok();
}

ScopedAStatus Session::revokeChallenge(int64_t challenge) {
    std::lock_guard lock(mLock);
    if (!canStart()) {
        ALOGW("Ignoring revokeChallenge in invalid session state");
        return ScopedAStatus::ok();
    }
    start(Operation::Revoke);
    // The wrapper sends message 8 even if the challenge no longer exists.
    mDevice->revokeChallenge(mDevice, static_cast<uint64_t>(challenge));
    return ScopedAStatus::ok();
}

ScopedAStatus Session::enroll(const HardwareAuthToken& token,
                              std::shared_ptr<ICancellationSignal>* cancellation) {
    std::lock_guard lock(mLock);
    if (!canStart()) {
        ALOGW("Ignoring enroll in invalid session state");
        *cancellation = ndk::SharedRefBase::make<Cancellation>(ref<Session>(), 0);
        return ScopedAStatus::ok();
    }
    start(Operation::Enroll);
    makeCancellation(cancellation);
    if (token.mac.size() != sizeof(hw_auth_token_t::hmac)) {
        reportStartError(-EINVAL);
        return ScopedAStatus::ok();
    }
    const auto legacyToken = toGoodixToken(token);
    reportStartError(mDevice->enroll(mDevice, &legacyToken));
    return ScopedAStatus::ok();
}

ScopedAStatus Session::enrollWithContext(const HardwareAuthToken& token,
                                         const common::OperationContext&,
                                         std::shared_ptr<ICancellationSignal>* cancellation) {
    return enroll(token, cancellation);
}

ScopedAStatus Session::authenticate(int64_t operationId,
                                    std::shared_ptr<ICancellationSignal>* cancellation) {
    std::lock_guard lock(mLock);
    if (!canStart()) {
        ALOGW("Ignoring authenticate in invalid session state");
        *cancellation = ndk::SharedRefBase::make<Cancellation>(ref<Session>(), 0);
        return ScopedAStatus::ok();
    }
    start(Operation::Authenticate);
    makeCancellation(cancellation);
    mAuthOperationId = static_cast<uint64_t>(operationId);
    reportStartError(mDevice->authenticate(mDevice, mAuthOperationId));
    return ScopedAStatus::ok();
}

ScopedAStatus Session::authenticateWithContext(
        int64_t operationId, const common::OperationContext&,
        std::shared_ptr<ICancellationSignal>* cancellation) {
    return authenticate(operationId, cancellation);
}

ScopedAStatus Session::detectInteraction(std::shared_ptr<ICancellationSignal>* cancellation) {
    std::lock_guard lock(mLock);
    if (!canStart()) {
        ALOGW("Ignoring detectInteraction in invalid session state");
        *cancellation = ndk::SharedRefBase::make<Cancellation>(ref<Session>(), 0);
        return ScopedAStatus::ok();
    }
    makeCancellation(cancellation);
    callbacks().post([callback = mCallback] { callback->onError(Error::UNABLE_TO_PROCESS, 0); });
    return ScopedAStatus::ok();
}

ScopedAStatus Session::detectInteractionWithContext(
        const common::OperationContext&, std::shared_ptr<ICancellationSignal>* cancellation) {
    return detectInteraction(cancellation);
}

ScopedAStatus Session::enumerateEnrollments() {
    std::lock_guard lock(mLock);
    if (!canStart()) {
        ALOGW("Ignoring enumerateEnrollments in invalid session state");
        return ScopedAStatus::ok();
    }
    start(Operation::Enumerate);
    reportStartError(mDevice->enumerate(mDevice));
    return ScopedAStatus::ok();
}

ScopedAStatus Session::removeEnrollments(const std::vector<int32_t>& ids) {
    std::lock_guard lock(mLock);
    if (!canStart()) {
        ALOGW("Ignoring removeEnrollments in invalid session state");
        return ScopedAStatus::ok();
    }
    if (ids.size() > kMaxEnrollments ||
        std::find(ids.begin(), ids.end(), 0) != ids.end()) {
        ALOGW("Invalid enrollment IDs passed to removeEnrollments");
        callbacks().post([callback = mCallback] { callback->onError(Error::UNABLE_TO_PROCESS, 0); });
        return ScopedAStatus::ok();
    }
    start(Operation::Remove);
    // The returned status can describe only the last ID. The callback lists
    // exactly the IDs the HAL removed, including partial successes.
    mDevice->remove(mDevice, ids.data(), static_cast<uint32_t>(ids.size()));
    return ScopedAStatus::ok();
}

ScopedAStatus Session::getAuthenticatorId() {
    std::lock_guard lock(mLock);
    if (!canStart()) {
        ALOGW("Ignoring getAuthenticatorId in invalid session state");
        return ScopedAStatus::ok();
    }
    const int64_t id = static_cast<int64_t>(mDevice->getAuthenticatorId(mDevice));
    callbacks().post([callback = mCallback, id] { callback->onAuthenticatorIdRetrieved(id); });
    return ScopedAStatus::ok();
}

ScopedAStatus Session::invalidateAuthenticatorId() {
    std::lock_guard lock(mLock);
    if (!canStart()) {
        ALOGW("Ignoring invalidateAuthenticatorId in invalid session state");
        return ScopedAStatus::ok();
    }
    start(Operation::Invalidate);
    mDevice->invalidateAuthenticatorId(mDevice);
    return ScopedAStatus::ok();
}

ScopedAStatus Session::resetLockout(const HardwareAuthToken& token) {
    std::lock_guard lock(mLock);
    if (!canStart()) {
        ALOGW("Ignoring resetLockout in invalid session state");
        return ScopedAStatus::ok();
    }
    const int result = token.mac.size() == sizeof(hw_auth_token_t::hmac)
            ? resetGoodixLockout(mDevice, toGoodixToken(token)) : -EINVAL;
    callbacks().post([callback = mCallback, result] {
        if (result == 0) {
            callback->onLockoutCleared();
        } else {
            callback->onError(Error::UNABLE_TO_PROCESS, 0);
        }
    });
    return ScopedAStatus::ok();
}

ScopedAStatus Session::cancel(uint64_t operation) {
    std::lock_guard lock(mLock);
    if (mClosed || operation != mOperationNumber ||
        (mOperation != Operation::Enroll && mOperation != Operation::Authenticate)) {
        return ScopedAStatus::ok();
    }
    const int result = cancelCapture();
    if (result != 0) {
        ALOGW("Goodix cancel returned %d", result);
    }
    cancelTimer().schedule(
            [target = std::weak_ptr<Session>(ref<Session>()), operation] {
                std::shared_ptr<ISessionCallback> callback;
                if (auto session = target.lock()) {
                    std::lock_guard guard(session->mLock);
                    if (session->mClosed || session->mOperation != Operation::Canceling ||
                        session->mOperationNumber != operation) {
                        return;
                    }
                    ALOGW("Goodix cancel timed out; recovering session to Idle");
                    ++session->mOperationNumber;
                    session->finish();
                    callback = session->mCallback;
                }
                if (callback) {
                    callbacks().post([callback] { callback->onError(Error::CANCELED, 0); });
                }
            },
            std::chrono::steady_clock::now() + kCancelTimeout);
    return ScopedAStatus::ok();
}

int Session::cancelCapture() {
    setLhbm(false);
    const int result = mDevice->cancel(mDevice);
    mOperation = Operation::Canceling;
    return result;
}

ScopedAStatus Session::close() {
    std::lock_guard lock(mLock);
    if (mClosed) return ScopedAStatus::ok();
    if (mOperation == Operation::Enroll || mOperation == Operation::Authenticate) {
        cancelCapture();
    }
    setLhbm(false);
    mOperation = Operation::Idle;
    mClosed = true;
    clearNotifyTargetIf(this);
    callbacks().post([callback = mCallback] { callback->onSessionClosed(); });
    return ScopedAStatus::ok();
}

void Session::forceClose() {
    std::lock_guard lock(mLock);
    if (mClosed) return;
    if (mOperation == Operation::Enroll || mOperation == Operation::Authenticate) {
        cancelCapture();
    }
    setLhbm(false);
    mOperation = Operation::Idle;
    mClosed = true;
    clearNotifyTargetIf(this);
}

bool Session::closed() const {
    std::lock_guard lock(mLock);
    return mClosed;
}

bool Session::clientDead() const {
    {
        std::lock_guard lock(mLock);
        if (mClientDead) return true;
    }
    auto binder = mCallback->asBinder();
    return AIBinder_isRemote(binder.get()) && AIBinder_ping(binder.get()) != STATUS_OK;
}

void Session::handleEvent(const GoodixEvent& event, uint64_t operationNumber) {
    std::unique_lock lock(mLock);
    if (mClosed) return;
    const bool lockoutExpired = event.type == GoodixMessage::Lockout && event.value == 0;
    if (!lockoutExpired && operationNumber != mOperationNumber) return;
    switch (event.type) {
        case GoodixMessage::Error: {
            if (mOperation == Operation::Idle) return;
            const auto code = event.value;
            if (code == static_cast<int32_t>(Error::CANCELED) &&
                mOperation != Operation::Canceling &&
                mOperation != Operation::Enroll && mOperation != Operation::Authenticate) return;
            const Error error = code >= kVendorBase ? Error::VENDOR :
                    code >= 0 && code <= static_cast<int32_t>(Error::BAD_CALIBRATION)
                    ? static_cast<Error>(code) : Error::UNKNOWN;
            finish();
            lock.unlock();
            mCallback->onError(error, code >= kVendorBase ? code - kVendorBase : 0);
            return;
        }
        case GoodixMessage::Acquired: {
            if (mOperation != Operation::Enroll && mOperation != Operation::Authenticate) return;
            const auto code = event.value;
            AcquiredInfo info = AcquiredInfo::UNKNOWN;
            int32_t vendorCode = 0;
            if (code == kCaptureStarted) {
                info = AcquiredInfo::START;
                if (mLit) {
                    mCapture = Capture::Started;
                    if (mIsAod && mPointerId == -1 && !mAodReleasePending) {
                        scheduleAodRelease(mLitSince + kAodReleaseTimeout);
                    }
                }
            } else if (code >= kVendorBase) {
                if (code == kGoodixFingerUp && mLit) {
                    // SystemUI also ends AOD on VENDOR. Don't forward a late
                    // release while a new touch is still waiting for START.
                    if (mCapture == Capture::Waiting) return;
                    setLhbm(false);
                }
                info = AcquiredInfo::VENDOR;
                vendorCode = code - kVendorBase;
            } else if (code >= 0 && code <= static_cast<int32_t>(AcquiredInfo::RETRYING_CAPTURE)) {
                info = static_cast<AcquiredInfo>(code);
            }
            if (info != AcquiredInfo::START && info != AcquiredInfo::VENDOR &&
                info != AcquiredInfo::UNKNOWN && info != AcquiredInfo::RETRYING_CAPTURE) {
                mCapture = Capture::Finished;
                if (mAodReleasePending) setLhbm(false);
            }
            lock.unlock();
            mCallback->onAcquired(info, vendorCode);
            return;
        }
        case GoodixMessage::Enrolling:
            if (mOperation != Operation::Enroll || event.remaining < 0) return;
            setLhbm(false);
            if (event.remaining == 0) finish();
            lock.unlock();
            if (event.value != 0 || event.remaining > 0) {
                mCallback->onEnrollmentProgress(event.value, event.remaining);
            } else {
                mCallback->onError(Error::UNABLE_TO_PROCESS, 0);
            }
            return;
        case GoodixMessage::Authenticated: {
            if (mOperation != Operation::Authenticate) return;
            setLhbm(false);
            if (event.value == 0) {
                lock.unlock();
                mCallback->onAuthenticationFailed();
                return;
            }
            const bool valid = validAuthResult(event.token, mAuthOperationId);
            finish();
            lock.unlock();
            if (valid) {
                mCallback->onAuthenticationSucceeded(event.value, toAidlToken(event.token));
            } else {
                mCallback->onError(Error::UNABLE_TO_PROCESS, 0);
            }
            return;
        }
        case GoodixMessage::ChallengeGenerated:
            if (mOperation != Operation::Generate) return;
            finish();
            lock.unlock();
            if (event.number != 0) {
                mCallback->onChallengeGenerated(static_cast<int64_t>(event.number));
            } else {
                mCallback->onError(Error::UNABLE_TO_PROCESS, 0);
            }
            return;
        case GoodixMessage::ChallengeRevoked:
            if (mOperation != Operation::Revoke) return;
            finish();
            lock.unlock();
            mCallback->onChallengeRevoked(static_cast<int64_t>(event.number));
            return;
        case GoodixMessage::AuthenticatorIdInvalidated:
            if (mOperation != Operation::Invalidate) return;
            finish();
            lock.unlock();
            mCallback->onAuthenticatorIdInvalidated(static_cast<int64_t>(event.number));
            return;
        case GoodixMessage::Enumerated:
        case GoodixMessage::Removed: {
            const bool enumerated = event.type == GoodixMessage::Enumerated;
            if (mOperation != (enumerated ? Operation::Enumerate : Operation::Remove)) return;
            std::vector<int32_t> ids;
            for (int32_t id : event.ids) {
                if (id != 0) ids.push_back(id);
            }
            finish();
            lock.unlock();
            if (enumerated) {
                mCallback->onEnrollmentsEnumerated(ids);
            } else {
                mCallback->onEnrollmentsRemoved(ids);
            }
            return;
        }
        case GoodixMessage::Lockout:
            if (event.value < -1) return;
            if (event.value != 0) {
                if (mOperation != Operation::Authenticate) return;
                finish();
            }
            lock.unlock();
            if (event.value == -1) {
                mCallback->onLockoutPermanent();
            } else if (event.value > 0) {
                // Flyme sends seconds; the AIDL callback expects milliseconds.
                mCallback->onLockoutTimed(std::chrono::milliseconds(
                        std::chrono::seconds(event.value)).count());
            } else {
                mCallback->onLockoutCleared();
            }
            return;
        case GoodixMessage::AuthenticatorId:
            return;
    }
}

int Session::setLhbm(bool enable) {
    // Cancel a queued power-on even if the panel never accepted the first write.
    if (!enable && !mLit) {
        ++mLhbmGeneration;
        return 0;
    }
    // A new DOWN starts another gesture even if the panel is already lit.
    if (mLit != enable && !android::base::WriteStringToFile(enable ? "1\n" : "0\n", kLhbm)) {
        const int error = errno;
        if (!enable) ALOGE("Disable LHBM: %s", strerror(error));
        return error;
    }
    mLit = enable;
    if (!enable) mIsAod = false;
    mCapture = Capture::Waiting;
    mAodReleasePending = false;
    ++mLhbmGeneration;
    if (enable) mLitSince = std::chrono::steady_clock::now();
    return 0;
}

ScopedAStatus Session::handlePointerDown(int32_t pointerId, bool isAod, int64_t gestureStart) {
    std::lock_guard lock(mLock);
    if (mClosed || (mOperation != Operation::Enroll && mOperation != Operation::Authenticate)) {
        return ScopedAStatus::ok();
    }
    const auto now = std::chrono::steady_clock::now();
    if (pointerId != -1) {
        mLastPhysicalTouch = now;
    } else if (mLastPhysicalTouch.time_since_epoch().count() != 0 &&
               now < mLastPhysicalTouch + kStaleSyntheticGuard) {
        ALOGD("Ignoring stale synthetic AOD pointer -1 after recent physical touch");
        return ScopedAStatus::ok();
    }
    ++mLhbmGeneration;
    mPointerId = pointerId;
    mGestureStart = gestureStart;
    illuminatePointer(isAod, now);
    return ScopedAStatus::ok();
}

static bool isPanelInAod() {
    std::string value;
    if (!android::base::ReadFileToString(kPowerMode, &value)) {
        return false;
    }
    char* end = nullptr;
    const long mode = std::strtol(value.c_str(), &end, 10);
    return end != value.c_str() && (mode == 1 || mode == 2);
}

void Session::illuminatePointer(bool isAod, std::chrono::steady_clock::time_point started) {
    const auto now = std::chrono::steady_clock::now();
    if (!mLit && isPanelInAod() && now < started + kAodExitTimeout) {
        if (now == started) {
            ALOGD("Deferring LHBM until panel exits AOD");
        }
        const auto next = std::min(now + kAodExitRetryInterval, started + kAodExitTimeout);
        lhbmTimer().schedule(
                [target = std::weak_ptr<Session>(ref<Session>()), generation = mLhbmGeneration,
                 isAod, started] {
                    if (auto session = target.lock()) {
                        std::lock_guard guard(session->mLock);
                        if (session->mClosed || session->mLhbmGeneration != generation) return;
                        session->illuminatePointer(isAod, started);
                    }
                },
                next);
        return;
    }
    // SystemUI can send a synthetic DOWN before SurfaceFlinger powers up the
    // panel. Retry EINVAL on the timer thread, leaving Binder free to cancel.
    const int error = setLhbm(true);
    if (error != 0) {
        const auto retryNow = std::chrono::steady_clock::now();
        const auto next = std::max(started + kPanelWakeDelay, retryNow + kPanelRetryInterval);
        if (!isAod || error != EINVAL || next > started + kPanelWakeTimeout) {
            ALOGE("Enable LHBM: %s", strerror(error));
            return;
        }
        lhbmTimer().schedule(
                [target = std::weak_ptr<Session>(ref<Session>()), generation = mLhbmGeneration,
                 started] {
                    if (auto session = target.lock()) {
                        std::lock_guard guard(session->mLock);
                        if (session->mClosed || session->mLhbmGeneration != generation ||
                            std::chrono::steady_clock::now() > started + kPanelWakeTimeout) return;
                        session->illuminatePointer(true, started);
                    }
                }, next);
        return;
    }
    // Keep AOD protection if a physical DOWN takes over after wake.
    mIsAod = mIsAod || isAod;
    if (mIsAod) {
        ALOGD("AOD LHBM requested, pointer %d", mPointerId);
        scheduleAodRelease(mLitSince + (mPointerId == -1 ? kSyntheticStartTimeout
                                                        : kAodReleaseTimeout));
    }
}

ScopedAStatus Session::handlePointerUp(int32_t pointerId, bool isAod, int64_t gestureStart) {
    std::lock_guard lock(mLock);
    if (mClosed) return ScopedAStatus::ok();
    if (pointerId != -1) {
        mLastPhysicalTouch = std::chrono::steady_clock::now();
    }
    // SystemUI can switch the finger over the sensor without another DOWN.
    // Conversely a later gesture can reuse the same MotionEvent pointer ID.
    const bool hasGesture = gestureStart > 0 && mGestureStart > 0;
    if (hasGesture ? gestureStart != mGestureStart : pointerId != mPointerId) {
        return ScopedAStatus::ok();
    }
    if (!mLit) {
        ++mLhbmGeneration;
        return ScopedAStatus::ok();
    }
    const bool aod = mIsAod || isAod;
    if (!aod || mCapture == Capture::Finished || pointerId != -1) {
        setLhbm(false);
        return ScopedAStatus::ok();
    }
    // The start timer can already be waiting for a result.
    if (mAodReleasePending) return ScopedAStatus::ok();
    mAodReleasePending = true;
    // A synthetic up is a framework timeout, not proof of physical release.
    if (mCapture != Capture::Waiting) {
        scheduleAodRelease(mLitSince + kAodEarlyUpTimeout);
    }
    return ScopedAStatus::ok();
}

void Session::scheduleAodRelease(std::chrono::steady_clock::time_point deadline) {
    lhbmTimer().schedule(
            [target = std::weak_ptr<Session>(ref<Session>()), generation = mLhbmGeneration] {
                if (auto session = target.lock()) {
                    std::lock_guard guard(session->mLock);
                    if (session->mLhbmGeneration != generation || !session->mLit) return;
                    // Bound the wait for Goodix, not the duration of a scan, while still
                    // guaranteeing LHBM turns off if Goodix stalls after START.
                    if (session->mCapture == Capture::Started &&
                        std::chrono::steady_clock::now() <
                                session->mLitSince + kAodCaptureTimeout) {
                        session->mAodReleasePending = true;
                        session->scheduleAodRelease(session->mLitSince + kAodCaptureTimeout);
                        return;
                    }
                    session->setLhbm(false);
                }
            },
            deadline);
}

ScopedAStatus Session::onPointerDown(int32_t pointerId, int32_t, int32_t, float, float) {
    return handlePointerDown(pointerId, pointerId == -1);
}

ScopedAStatus Session::onPointerDownWithContext(const PointerContext& context) {
    return handlePointerDown(context.pointerId, context.isAod || context.pointerId == -1,
                             context.gestureStart);
}

ScopedAStatus Session::onPointerUp(int32_t pointerId) {
    return handlePointerUp(pointerId, pointerId == -1);
}

ScopedAStatus Session::onPointerUpWithContext(const PointerContext& context) {
    return handlePointerUp(context.pointerId, context.isAod || context.pointerId == -1,
                           context.gestureStart);
}

ScopedAStatus Session::onPointerCancelWithContext(const PointerContext&) {
    std::lock_guard lock(mLock);
    if (mClosed) return ScopedAStatus::ok();
    setLhbm(false);
    return ScopedAStatus::ok();
}

ScopedAStatus Session::onContextChanged(const common::OperationContext&) {
    std::lock_guard lock(mLock);
    return ScopedAStatus::ok();
}

ScopedAStatus Session::setIgnoreDisplayTouches(bool) {
    std::lock_guard lock(mLock);
    return ScopedAStatus::ok();
}

ScopedAStatus Session::onUiReady() {
    std::lock_guard lock(mLock);
    return ScopedAStatus::ok();
}

}  // namespace mvenus
