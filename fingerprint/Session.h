/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "Goodix.h"

#include <aidl/android/hardware/biometrics/fingerprint/BnSession.h>
#include <aidl/android/hardware/biometrics/fingerprint/ISessionCallback.h>

#include <atomic>
#include <chrono>
#include <mutex>

namespace mvenus {
namespace common = aidl::android::hardware::biometrics::common;
namespace fingerprint = aidl::android::hardware::biometrics::fingerprint;
using aidl::android::hardware::biometrics::common::ICancellationSignal;
using aidl::android::hardware::keymaster::HardwareAuthToken;
using ndk::ScopedAStatus;

struct GoodixEvent;

class Session final : public fingerprint::BnSession {
  public:
    Session(GoodixDevice* device, std::shared_ptr<fingerprint::ISessionCallback> callback);
    ~Session() override;

    static void setNotifyTarget(const std::shared_ptr<Session>& session);
    static void clearNotifyTargetIf(const Session* expected);
    static void notify(const void* message, void* context);
    binder_status_t linkClientDeath();
    bool closed() const;
    bool clientDead() const;
    void forceClose();

    ScopedAStatus generateChallenge() override;
    ScopedAStatus revokeChallenge(int64_t challenge) override;
    ScopedAStatus enroll(const HardwareAuthToken& token,
                         std::shared_ptr<ICancellationSignal>* cancellation) override;
    ScopedAStatus authenticate(int64_t operationId,
                               std::shared_ptr<ICancellationSignal>* cancellation) override;
    ScopedAStatus detectInteraction(std::shared_ptr<ICancellationSignal>* cancellation) override;
    ScopedAStatus enumerateEnrollments() override;
    ScopedAStatus removeEnrollments(const std::vector<int32_t>& ids) override;
    ScopedAStatus getAuthenticatorId() override;
    ScopedAStatus invalidateAuthenticatorId() override;
    ScopedAStatus resetLockout(const HardwareAuthToken& token) override;
    ScopedAStatus close() override;
    ScopedAStatus onPointerDown(int32_t pointerId, int32_t x, int32_t y, float minor,
                               float major) override;
    ScopedAStatus onPointerUp(int32_t pointerId) override;
    ScopedAStatus onUiReady() override;

    ScopedAStatus authenticateWithContext(
            int64_t operationId, const common::OperationContext& context,
            std::shared_ptr<ICancellationSignal>* cancellation) override;
    ScopedAStatus enrollWithContext(
            const HardwareAuthToken& token, const common::OperationContext& context,
            std::shared_ptr<ICancellationSignal>* cancellation) override;
    ScopedAStatus detectInteractionWithContext(
            const common::OperationContext& context,
            std::shared_ptr<ICancellationSignal>* cancellation) override;
    ScopedAStatus onPointerDownWithContext(const fingerprint::PointerContext& context) override;
    ScopedAStatus onPointerUpWithContext(const fingerprint::PointerContext& context) override;
    ScopedAStatus onContextChanged(const common::OperationContext& context) override;
    ScopedAStatus onPointerCancelWithContext(const fingerprint::PointerContext& context) override;
    ScopedAStatus setIgnoreDisplayTouches(bool shouldIgnore) override;

    ScopedAStatus cancel(uint64_t operation);

  private:
    enum class Operation {
        Idle, Generate, Revoke, Enroll, Authenticate, Enumerate, Remove, Invalidate, Canceling
    };

    void handleEvent(const GoodixEvent& event, uint64_t operationNumber);
    void clientDied();
    int cancelCapture();
    bool canStart() const;
    void start(Operation operation);
    void finish();
    void reportStartError(int result);
    void makeCancellation(std::shared_ptr<ICancellationSignal>* out);
    int setLhbm(bool enable);
    void illuminatePointer(bool isAod, std::chrono::steady_clock::time_point started);
    void scheduleAodRelease(std::chrono::steady_clock::time_point deadline);
    ScopedAStatus handlePointerDown(int32_t pointerId, bool isAod, int64_t gestureStart = 0);
    ScopedAStatus handlePointerUp(int32_t pointerId, bool isAod, int64_t gestureStart = 0);

    GoodixDevice* const mDevice;
    const std::shared_ptr<fingerprint::ISessionCallback> mCallback;
    ndk::ScopedAIBinder_DeathRecipient mDeathRecipient;
    mutable std::mutex mLock;
    bool mClosed = false;
    bool mClientDead = false;
    Operation mOperation = Operation::Idle;
    std::atomic<uint64_t> mOperationNumber = 0;
    uint64_t mAuthOperationId = 0;

    bool mLit = false;
    bool mIsAod = false;
    enum class Capture { Waiting, Started, Finished };
    Capture mCapture = Capture::Waiting;
    bool mAodReleasePending = false;
    int32_t mPointerId = 0;
    int64_t mGestureStart = 0;
    uint64_t mLhbmGeneration = 0;
    std::chrono::steady_clock::time_point mLitSince;
    std::chrono::steady_clock::time_point mLastPhysicalTouch{};
};

}  // namespace mvenus
