// Meteor Lake C10 eDP PLL readout and HBR3 register image.
#pragma once

#include <stdint.h>

struct XifbC10Pll {
    uint8_t pll[20];
    uint8_t common;
    uint8_t tx;
};
static_assert(sizeof(XifbC10Pll) == 22, "C10 readout is 22 bytes");

// 38.4 MHz reference. C10 divides the VCO down to DP symbol clock.
static inline uint32_t xifbC10DpClockKHz(const XifbC10Pll &image)
{
    const uint8_t *pll = image.pll;
    if (!(pll[0] & 4u) || (pll[15] & 0x38u)) return 0;
    const uint32_t multiplier = ((static_cast<uint32_t>(pll[3] & 0xfu) << 8) | pll[2]) / 2u + 16u;
    uint64_t frequency = 38400ull * (multiplier << 16);
    if (pll[0] & 0x10u) {
        const uint32_t denominator = static_cast<uint32_t>(pll[10]) << 8 | pll[9];
        const uint32_t quotient = static_cast<uint32_t>(pll[12]) << 8 | pll[11];
        const uint32_t remainder = static_cast<uint32_t>(pll[14]) << 8 | pll[13];
        if (!denominator) return 0;
        frequency += 38400ull * quotient + (38400ull * remainder + denominator / 2u) / denominator;
    }
    const uint32_t divisor = 10u << ((pll[15] & 7u) + 16u);
    return static_cast<uint32_t>((frequency + divisor / 2u) / divisor);
}

// Intel's Meteor Lake C10 DP HBR3 profile, referenced by intel_cx0_phy.c.
// The exact boot image is retained separately for returning to the 60 Hz GOP link.
static inline XifbC10Pll xifbC10Hbr3()
{
    return {{0x34, 0x00, 0x84, 0x01, 0x30, 0x0f, 0x3d, 0x98, 0x01, 0x01,
             0x00, 0x00, 0xf0, 0x00, 0x00, 0x00, 0x84, 0x0f, 0xe5, 0x23},
            0x21, 0x10};
}

enum class XifbC10ClockResult { applied, portBusy, invalidState, restored, restoreFailed };

// Clock portion of the Pipe A modeset. Call with transcoder A and DDI disabled,
// D2D inactive, and AUX available. The caller owns pipe and link rollback.
template <typename Port>
XifbC10ClockResult xifbC10SwitchClock(Port &port, const XifbC10Pll &target)
{
    constexpr uint32_t ddi = 0x64000, buffer1 = 0x64004, buffer2 = 0x64008;
    constexpr uint32_t clock = 0x640e0, frequency = 0x64030, timer = 0x640d8;
    constexpr uint32_t transcoder = 0x70008;
    constexpr uint32_t enabled = 1u << 31, transcoderActive = 1u << 30;
    constexpr uint32_t d2dEnable = 1u << 29, d2dActive = 1u << 28, idle = 1u << 7;
    constexpr uint32_t requests = (1u << 31) | (1u << 27), acknowledgements = (1u << 30) | (1u << 26);
    constexpr uint32_t lane0Request = 1u << 31, lane0Ack = 1u << 30, lane0RefAck = 1u << 28;
    constexpr uint32_t powerUpdate = (1u << 25) | (1u << 24), powerState = 0xffu << 16;
    constexpr uint32_t readyBoth = 0x22u << 16;
    constexpr uint16_t control = 0xc70;
    constexpr uint8_t access = 1u << 2, master = 1u << 1, update = 1u;

    if ((port.read(transcoder) & (enabled | transcoderActive)) || (port.read(ddi) & enabled) ||
        (port.read(buffer1) & (d2dEnable | d2dActive | idle)) != idle)
        return XifbC10ClockResult::portBusy;

    const uint32_t savedClock = port.read(clock);
    const uint32_t savedFrequency = port.read(frequency);
    const uint32_t savedPower = port.read(buffer2) & powerState;
    const uint32_t targetFrequency = xifbC10DpClockKHz(target);
    if (!targetFrequency || !savedFrequency ||
        (savedClock & (requests | acknowledgements | lane0RefAck)) != (lane0Request | lane0Ack | lane0RefAck))
        return XifbC10ClockResult::invalidState;

    const uint32_t savedTimer = port.read(timer);
    port.write(timer, (savedTimer & ~0xffffffu) | 0xa000u);
    uint8_t savedControl = 0;
    const bool controlSaved = port.phy(control, savedControl, false);
    const bool opened = controlSaved && port.phyWrite(control, (savedControl | access) & ~update);
    XifbC10Pll original {};
    auto readImage = [&](XifbC10Pll &image) {
        for (unsigned i = 0; i < sizeof image.pll; ++i) {
            if (!port.phy(static_cast<uint16_t>(0xc00u + i), image.pll[i], false)) return false;
        }
        return port.phy(0xc20, image.common, false) && port.phy(0xc30, image.tx, false);
    };
    auto finish = [&](XifbC10ClockResult result) {
        const bool closed = !controlSaved || port.phyWrite(control, savedControl & ~update);
        port.write(timer, savedTimer);
        return closed ? result : XifbC10ClockResult::restoreFailed;
    };
    if (!opened || !readImage(original) || xifbC10DpClockKHz(original) != savedFrequency)
        return finish(XifbC10ClockResult::invalidState);

    auto setPower = [&](uint32_t state) {
        if (!port.wait(buffer2, powerUpdate, 0, 10000)) return false;
        port.write(buffer2, (port.read(buffer2) & ~(powerState | powerUpdate)) | state);
        port.write(buffer2, port.read(buffer2) | powerUpdate);
        return port.wait(buffer2, powerUpdate, 0, 10000);
    };
    auto apply = [&](const XifbC10Pll &image, uint32_t rate) {
        port.write(clock, port.read(clock) & ~requests);
        if (!port.wait(clock, acknowledgements, 0, 10000) || !setPower(readyBoth))
            return false;

        for (unsigned i = 0; i < sizeof image.pll; ++i) {
            if (!port.phyWrite(static_cast<uint16_t>(0xc00u + i), image.pll[i])) return false;
        }
        if (!port.phyWrite(0xc20, image.common) || !port.phyWrite(0xc30, image.tx) ||
            !port.phyWrite(control, savedControl | access | master | update))
            return false;
        XifbC10Pll observed {};
        if (!readImage(observed) || xifbC10DpClockKHz(observed) != rate) return false;

        port.write(frequency, rate);
        port.write(clock, (port.read(clock) & ~requests) | lane0Request);
        return port.wait(clock, acknowledgements, lane0Ack, 10000) &&
               port.read(frequency) == rate && setPower(savedPower);
    };
    if (apply(target, targetFrequency)) {
        const auto result = finish(XifbC10ClockResult::applied);
        if (result == XifbC10ClockResult::applied) return result;
        // A failed mailbox close is a failed transaction even if the clock locked.
        port.write(timer, (savedTimer & ~0xffffffu) | 0xa000u);
        if (!port.phyWrite(control, (savedControl | access) & ~update))
            return finish(XifbC10ClockResult::restoreFailed);
    }
    const bool restored = apply(original, savedFrequency);
    return finish(restored ? XifbC10ClockResult::restored : XifbC10ClockResult::restoreFailed);
}
