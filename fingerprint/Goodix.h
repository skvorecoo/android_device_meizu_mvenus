/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <hardware/hardware.h>
#include <hardware/hw_auth_token.h>

#include <cstddef>
#include <cstdint>

namespace mvenus {

constexpr int kMaxEnrollments = 5;

// Private arm64 ABI of gf_fingerprint.default.so from Flyme 11.0.6.1G.
// The service validates the module version, PLT bindings, and function slots before opening.
struct GoodixDevice {
    hw_device_t common;
    using Notify = void (*)(const void* message, void* context);
    Notify notify;
    int (*setNotify)(GoodixDevice*, Notify);
    int (*generateChallenge)(GoodixDevice*);
    int (*revokeChallenge)(GoodixDevice*, uint64_t);
    int (*enroll)(GoodixDevice*, const hw_auth_token_t*);
    uint64_t (*getAuthenticatorId)(GoodixDevice*);
    uint64_t (*invalidateAuthenticatorId)(GoodixDevice*);
    int (*cancel)(GoodixDevice*);
    int (*enumerate)(GoodixDevice*);
    int (*remove)(GoodixDevice*, const int32_t* ids, uint32_t count);
    int (*setActiveGroup)(GoodixDevice*, uint32_t, const char*);
    int (*authenticate)(GoodixDevice*, uint64_t operationId);
    uintptr_t reservedD8;
    int (*resetLockout)(GoodixDevice*);
};

static_assert(sizeof(hw_auth_token_t) == 69);
static_assert(offsetof(GoodixDevice, setNotify) == 0x80);
static_assert(offsetof(GoodixDevice, generateChallenge) == 0x88);
static_assert(offsetof(GoodixDevice, revokeChallenge) == 0x90);
static_assert(offsetof(GoodixDevice, enroll) == 0x98);
static_assert(offsetof(GoodixDevice, getAuthenticatorId) == 0xa0);
static_assert(offsetof(GoodixDevice, invalidateAuthenticatorId) == 0xa8);
static_assert(offsetof(GoodixDevice, cancel) == 0xb0);
static_assert(offsetof(GoodixDevice, enumerate) == 0xb8);
static_assert(offsetof(GoodixDevice, remove) == 0xc0);
static_assert(offsetof(GoodixDevice, setActiveGroup) == 0xc8);
static_assert(offsetof(GoodixDevice, authenticate) == 0xd0);
static_assert(offsetof(GoodixDevice, resetLockout) == 0xe0);

bool setupResetLockout(const hw_module_t* module);
int resetGoodixLockout(GoodixDevice* device, const hw_auth_token_t& token);

enum class GoodixMessage : int32_t {
    Error = -1,
    Acquired = 1,
    Enrolling = 3,
    Removed = 4,
    Authenticated = 5,
    Enumerated = 6,
    ChallengeGenerated = 7,
    ChallengeRevoked = 8,
    AuthenticatorId = 9,
    AuthenticatorIdInvalidated = 10,
    Lockout = 12,
};

}  // namespace mvenus
