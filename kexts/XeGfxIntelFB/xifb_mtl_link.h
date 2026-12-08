// Port A eDP link training for the Meteor Lake 8b/10b four-lane link.
#pragma once

#include "xifb_mtl_c10.h"

enum class XifbMtlLinkResult { trained, invalidState, quiesceFailed, clockFailed, sinkFailed, sourceFailed,
                              clockRecoveryFailed, equalizationFailed, alignmentLost };

static inline bool xifbMtlLaneStatus(const uint8_t (&status)[6], uint8_t mask)
{
    const unsigned pairs = mask | (mask << 4);
    return (status[0] & pairs) == pairs && (status[1] & pairs) == pairs;
}

// Map the receiver's requested voltage swing and pre-emphasis into DP_TRAINING_LANEn_SET.
static inline void xifbMtlRequestedLevels(const uint8_t (&status)[6], uint8_t (&levels)[4])
{
    for (unsigned lane = 0; lane < 4; ++lane) {
        const unsigned request = (status[4 + lane / 2] >> (4 * (lane % 2))) & 0xf;
        const unsigned swing = request & 3u;
        const unsigned maxEmphasis = 3u - swing;
        const unsigned emphasis = (request >> 2) < maxEmphasis ? (request >> 2) : maxEmphasis;
        levels[lane] = static_cast<uint8_t>(swing | (emphasis << 3) |
                                          (swing >= 3u ? 4u : 0u) |
                                          (emphasis >= maxEmphasis ? 32u : 0u));
    }
}

static inline int xifbFindLinkRateIndex(const uint8_t (&table)[16], uint32_t rateKHz)
{
    for (unsigned i = 0; i < 8; ++i) {
        const uint32_t entry = static_cast<uint32_t>(table[2 * i]) |
                               (static_cast<uint32_t>(table[2 * i + 1]) << 8);
        if (!entry) break;
        if (entry * 20u == rateKHz) return static_cast<int>(i);
    }
    return -1;
}

template <typename Port>
bool xifbQuiesceMtlLink(Port &port)
{
    constexpr uint32_t ddi = 0x64000, buffer = 0x64004, transport = 0x60540;
    constexpr uint32_t enable = 1u << 31, d2dEnable = 1u << 29, d2dActive = 1u << 28, phyIdle = 1u << 7;
    if (port.read(ddi) & enable) port.write(ddi, port.read(ddi) & ~enable);
    if (!port.wait(buffer, phyIdle, phyIdle, 10000)) return false;
    if (port.read(buffer) & d2dEnable) port.write(buffer, port.read(buffer) & ~d2dEnable);
    if (!port.wait(buffer, d2dActive, 0, 1000)) return false;
    if (port.read(transport) & enable) port.write(transport, port.read(transport) & ~enable);
    return true;
}

// The caller quiesces Pipe A and owns the full display rollback. Both 162 MHz
// recovery and 810 MHz operation use this path, with a matching sink link rate.
template <typename Port>
XifbMtlLinkResult xifbTrainMtlLink(Port &port, const XifbC10Pll &target,
                                  uint32_t ddiActive, uint32_t transportActive, uint32_t funcActive)
{
    constexpr uint32_t ddi = 0x64000, buffer = 0x64004, func = 0x60400, transport = 0x60540, transportStatus = 0x60544;
    constexpr uint32_t enable = 1u << 31, enhanced = 1u << 18;
    constexpr uint32_t d2dEnable = 1u << 29, d2dActive = 1u << 28, phyIdle = 1u << 7;
    constexpr uint32_t patternMask = 7u << 8, idleDone = 1u << 25;
    constexpr uint16_t patternIdle = 2u << 8, patternNormal = 3u << 8;
    const uint32_t rate = xifbC10DpClockKHz(target);
    if ((port.read(0x70008) & 0xc0000000u) ||
        (rate != 162000 && rate != 810000) || !(ddiActive & enable) ||
        !(transportActive & enable) || !(funcActive & enable))
        return XifbMtlLinkResult::invalidState;

    uint8_t caps[16] {}, rateTable[16] {}, currentLevels[4] {}, downspread = 0, dscEnable = 0;
    if (!port.auxRead(0x103, currentLevels, sizeof currentLevels) ||
        !port.auxRead(0x107, &downspread, 1) ||
        !port.auxRead(0x000, caps, sizeof caps) ||
        !port.auxRead(0x010, rateTable, sizeof rateTable))
        return XifbMtlLinkResult::sinkFailed;
    (void)port.auxRead(0x160, &dscEnable, 1);
    if ((caps[14] & 0x80u) && !port.auxRead(0x2200, caps, sizeof caps)) return XifbMtlLinkResult::sinkFailed;

    const bool useRateSelect = (rateTable[0] | rateTable[1]) != 0;
    const int rateIdx = useRateSelect ? xifbFindLinkRateIndex(rateTable, rate) : -1;
    const uint8_t linkRate = rate == 810000 ? 0x1e : 0x06;
    if (caps[1] < linkRate || (caps[2] & 0x1fu) < 4 || (rate == 810000 && !(caps[3] & 0x80u)) ||
        (useRateSelect && rateIdx < 0))
        return XifbMtlLinkResult::invalidState;
    const bool useEnhanced = (caps[2] & 0x80u) && (transportActive & enhanced);
    const uint32_t baseTransport = (transportActive & ~(patternMask | enhanced)) | (useEnhanced ? enhanced : 0);
    const uint32_t eqDelayUs = (caps[14] & 0x7fu) ? 4000u * (caps[14] & 0x7fu) : 400u;

    if ((port.read(ddi) & enable) || (port.read(buffer) & (d2dEnable | d2dActive)) ||
        (port.read(transport) & enable)) {
        if (port.read(func) & enable) port.write(func, funcActive & ~enable);
        if (!xifbQuiesceMtlLink(port)) return XifbMtlLinkResult::quiesceFailed;
    }

    if (port.read(0x64030) != rate) {
        if (port.read(func) & enable) port.write(func, funcActive & ~enable);
        if (xifbC10SwitchClock(port, target) != XifbC10ClockResult::applied)
            return XifbMtlLinkResult::clockFailed;
    }

    // Display 12+ (MTL Display 14) routes DP_TP_CTL through the transcoder;
    // TRANS_DDI_FUNC_CTL must be enabled before DP_TP_CTL, D2D and DDI_BUF_CTL.
    port.write(func, funcActive);
    port.write(transport, baseTransport); // TPS1 in the source.
    port.write(buffer, port.read(buffer) | d2dEnable);
    if (!port.wait(buffer, d2dActive, d2dActive, 1000)) return XifbMtlLinkResult::sourceFailed;
    port.write(ddi, ddiActive);
    if (!port.wait(buffer, phyIdle, 0, 10000)) return XifbMtlLinkResult::sourceFailed;

    const uint8_t d0 = 1;
    const uint8_t normal = 0;
    const uint8_t config[2] = {useRateSelect ? static_cast<uint8_t>(0u) : linkRate,
                               static_cast<uint8_t>(4u | (useEnhanced ? 0x80u : 0))};
    const uint8_t rateSelect = useRateSelect ? static_cast<uint8_t>(rateIdx) : 0u;
    const uint8_t downspreadOut = static_cast<uint8_t>(downspread & ~0x10u); // Keep MSA_IGNORE, SSC off.
    const uint8_t coding = 1;
    if (!port.auxWrite(0x600, &d0, 1)) return XifbMtlLinkResult::sinkFailed;
    port.delay(1000);
    if (!port.auxWrite(0x102, &normal, 1) || !port.auxWrite(0x100, config, sizeof config) ||
        (useRateSelect && !port.auxWrite(0x115, &rateSelect, 1)) ||
        !port.auxWrite(0x107, &downspreadOut, 1) || !port.auxWrite(0x108, &coding, 1))
        return XifbMtlLinkResult::sinkFailed;
    port.linkTrainingConfig(rate, rateIdx, config[0], config[1], downspreadOut, dscEnable);

    uint8_t levels[4] = {currentLevels[0], currentLevels[1], currentLevels[2], currentLevels[3]};
    auto trainPhase = [&](uint32_t source, uint8_t sink, unsigned tries, uint32_t delay, bool equalize) {
        port.write(transport, baseTransport | source);
        // Keep the firmware's C10 taps until the receiver asks for new levels.
        // Write the TPS selector once. Subsequent adjustments update only lane
        // levels, giving the sink a continuous clock recovery pattern.
        const uint8_t tx[5] = {sink, levels[0], levels[1], levels[2], levels[3]};
        if (!port.auxWrite(0x102, tx, sizeof tx)) return false;
        for (unsigned attempt = 0; attempt < tries; ++attempt) {
            port.delay(delay);
            uint8_t status[6] {};
            const bool read = port.auxRead(0x202, status, sizeof status);
            port.linkTrainingSample(rate, sink, attempt, read, status, levels);
            if (!read) return false;
            if (!equalize && xifbMtlLaneStatus(status, 1)) return true;
            if (equalize) {
                if (xifbMtlLaneStatus(status, 7) && (status[2] & 1u)) return true;
                if (!xifbMtlLaneStatus(status, 1)) return false;
            }
            uint8_t requested[4] {};
            xifbMtlRequestedLevels(status, requested);
            bool changed = false;
            for (unsigned lane = 0; lane < 4; ++lane)
                changed |= (levels[lane] & 0x1bu) != (requested[lane] & 0x1bu);
            if (attempt + 1 < tries && changed) {
                if (!port.setLevels(requested)) return false;
                for (unsigned lane = 0; lane < 4; ++lane) levels[lane] = requested[lane];
                if (!port.auxWrite(0x103, levels, sizeof levels)) return false;
            }
        }
        return false;
    };
    XifbMtlLinkResult result = XifbMtlLinkResult::trained;
    if (!trainPhase(0, 0x21, 10, 400, false)) {
        result = XifbMtlLinkResult::clockRecoveryFailed;
    } else {
        const bool tps4 = caps[3] & 0x80u;
        const bool tps3 = caps[2] & 0x40u;
        if (!trainPhase(tps4 ? 5u << 8 : tps3 ? 4u << 8 : 1u << 8,
                        tps4 ? 7 : tps3 ? 0x23 : 0x22, 5, eqDelayUs, true))
            result = XifbMtlLinkResult::equalizationFailed;
        else {
            port.write(transport, baseTransport | patternIdle);
            if (!port.wait(transportStatus, idleDone, idleDone, 2000))
                result = XifbMtlLinkResult::sourceFailed;
        }
    }
    if (!port.auxWrite(0x102, &normal, 1)) return XifbMtlLinkResult::sinkFailed;
    port.write(transport, baseTransport | patternNormal);
    if (result != XifbMtlLinkResult::trained) return result;

    if (dscEnable & 1u) {
        uint8_t curDsc = 0;
        if (!port.auxRead(0x160, &curDsc, 1) || !(curDsc & 1u))
            (void)port.auxWrite(0x160, &dscEnable, 1);
    }
    port.delay(400);
    uint8_t status[6] {};
    return port.auxRead(0x202, status, sizeof status) && xifbMtlLaneStatus(status, 7) && (status[2] & 1u)
        ? XifbMtlLinkResult::trained : XifbMtlLinkResult::alignmentLost;
}
