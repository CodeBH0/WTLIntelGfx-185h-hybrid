// Pure-C++ panel backlight persistence & state machine for XeGfxIntelFB.
// Shares the NullMoth NVRAM variable ("nullmoth-backlight", v2 little-endian 0..65535) so brightness
// persists across Intel->Intel, NVIDIA->NVIDIA, and Intel<->NVIDIA reboots.
// Zero IOKit dependencies so this header can be compiled and tested directly on host under ASan+UBSan.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define XIFB_BL_NV_VAR "nullmoth-backlight"

enum : int32_t {
    kXifbBlMax = 65535,              // 0xFFFF, matches NullMoth kNVRMBacklightMax
    kXifbBlAppleDefaultMax = 255,    // AppleBacklightDisplay default power-state max
    kXifbBlSaveDelaySec = 2,
    kXifbBlLegacyMinPct = 5,
};

enum class XifbBlKey : uint8_t {
    Other = 0,
    Brightness,
    LinearBrightness,
    BrightnessProbe,
    LinearBrightnessProbe,
};

struct XifbBacklightState {
    bool initialized = false;
    bool haveSaved = false;
    bool userSeen = false;
    int32_t userLevel = kXifbBlMax;
    int32_t appliedLevel = kXifbBlMax;
    int32_t persistPending = -1;
    uint64_t persistDeadline = 0;
};

struct XifbBlDecision {
    bool handled = false;
    bool isProbe = false;
    bool startupDefault = false;
    bool isUserRequest = false;
    bool applyPwm = false;
    int32_t applyLevel = 0;
    bool syncSelfKey = false;
    bool syncOtherKey = false;
    int32_t syncLevel = 0;
    bool schedulePersist = false;
};

static inline uint32_t xifbBlClampLevel(uint32_t level)
{
    return level > (uint32_t)kXifbBlMax ? (uint32_t)kXifbBlMax : level;
}

static inline uint32_t xifbBlFromLegacyPercent(uint32_t percent)
{
    if (percent <= (uint32_t)kXifbBlLegacyMinPct) return 0;
    if (percent >= 100u) return (uint32_t)kXifbBlMax;
    const uint32_t span = 100u - (uint32_t)kXifbBlLegacyMinPct;
    return ((percent - (uint32_t)kXifbBlLegacyMinPct) * (uint32_t)kXifbBlMax + span / 2u) / span;
}

// Decodes NullMoth's "nullmoth-backlight" NVRAM payload:
// - 1 byte: legacy percent 0..100
// - 3 bytes, version 1: LE uint16 over full 0..100% span
// - 3 bytes, version 2: LE uint16 logical 0..65535
static inline bool xifbBlDecodeNvram(const uint8_t *bytes, size_t len, uint32_t &outLevel)
{
    if (!bytes) return false;
    if (len == 1 && bytes[0] <= 100u) {
        outLevel = xifbBlFromLegacyPercent(bytes[0]);
        return true;
    }
    if (len == 3 && (bytes[0] == 1u || bytes[0] == 2u)) {
        uint32_t v = (uint32_t)bytes[1] | ((uint32_t)bytes[2] << 8);
        if (bytes[0] == 1u) {
            const uint32_t pct = (v * 100u + (uint32_t)kXifbBlMax / 2u) / (uint32_t)kXifbBlMax;
            v = xifbBlFromLegacyPercent(pct);
        }
        outLevel = xifbBlClampLevel(v);
        return true;
    }
    return false;
}

static inline void xifbBlEncodeNvram(uint32_t level, uint8_t out[3])
{
    const uint32_t clamped = xifbBlClampLevel(level);
    out[0] = 2u;
    out[1] = (uint8_t)(clamped & 0xffu);
    out[2] = (uint8_t)((clamped >> 8) & 0xffu);
}

// Maps logical 0..65535 to 1..100% of the hardware PWM period so the panel never goes black.
static inline uint32_t xifbBlDutyFromLevel(uint32_t freq, uint32_t level)
{
    if (!freq) return 0;
    const uint64_t v = xifbBlClampLevel(level);
    const uint64_t num = (uint64_t)freq * ((uint64_t)kXifbBlMax + v * 99ull);
    const uint64_t den = 100ull * (uint64_t)kXifbBlMax;
    return (uint32_t)((num + den / 2ull) / den);
}

static inline int32_t xifbBlLevelFromDuty(uint32_t freq, uint32_t duty)
{
    if (!freq) return -1;
    const uint64_t f = freq;
    const uint64_t d100 = (uint64_t)duty * 100ull;
    if (d100 <= f) return 0;
    if (duty >= freq) return kXifbBlMax;
    const uint64_t num = (d100 - f) * (uint64_t)kXifbBlMax;
    const uint64_t den = 99ull * f;
    const uint64_t lvl = (num + den / 2ull) / den;
    return (int32_t)(lvl > (uint64_t)kXifbBlMax ? (uint64_t)kXifbBlMax : lvl);
}

static inline void xifbBlInit(XifbBacklightState &s, bool hasSaved, uint32_t savedLevel, int32_t hwLevel)
{
    const int32_t fallback = hwLevel < 0 ? kXifbBlMax : (int32_t)xifbBlClampLevel((uint32_t)hwLevel);
    s.initialized = true;
    s.haveSaved = hasSaved;
    s.userSeen = false;
    s.userLevel = hasSaved ? (int32_t)xifbBlClampLevel(savedLevel) : fallback;
    s.appliedLevel = s.userLevel;
    s.persistPending = -1;
    s.persistDeadline = 0;
}

static inline bool xifbBlIsStartupDefault(bool userRequest, int32_t level, const XifbBacklightState &s)
{
    return userRequest && s.haveSaved && !s.userSeen &&
           level == kXifbBlMax && s.userLevel < kXifbBlMax;
}

static inline XifbBlDecision xifbBlHandleSet(XifbBacklightState &s, XifbBlKey key,
                                             uint32_t value, bool hasValueKey, uint64_t persistDeadline)
{
    XifbBlDecision d {};
    if (key == XifbBlKey::Other) return d;

    const int32_t clamped = (int32_t)xifbBlClampLevel(value);
    d.handled = true;

    if (key == XifbBlKey::BrightnessProbe || key == XifbBlKey::LinearBrightnessProbe) {
        // CoreDisplay converts between user and linear brightness by writing one probe
        // and reading the other; keep both probes equal without driving hardware PWM.
        d.isProbe = true;
        d.syncOtherKey = true;
        d.syncLevel = clamped;
        return d;
    }

    bool userRequest = hasValueKey;
    const bool startupDefault = xifbBlIsStartupDefault(userRequest, clamped, s);
    if (startupDefault) {
        d.startupDefault = true;
        userRequest = false;
    } else if (userRequest) {
        // An echo of the exact saved level before the user moves does not unlock startup max overrides.
        if (!s.haveSaved || clamped != s.userLevel)
            s.userSeen = true;
    }

    if (userRequest) {
        d.isUserRequest = true;
        s.userLevel = clamped;
        s.appliedLevel = clamped;
        d.applyPwm = true;
        d.applyLevel = clamped;
        d.syncOtherKey = true;
        d.syncLevel = clamped;
        if (s.userSeen) {
            s.persistPending = clamped;
            s.persistDeadline = persistDeadline;
            d.schedulePersist = true;
        }
    } else {
        int32_t target = s.userLevel;
        int32_t out = clamped;
        if (value == (uint32_t)kXifbBlAppleDefaultMax || out > target)
            out = target;
        s.appliedLevel = out;
        d.applyPwm = true;
        d.applyLevel = out;
        if (startupDefault) {
            d.syncSelfKey = true;
            d.syncOtherKey = true;
            d.syncLevel = target;
        }
    }
    return d;
}
