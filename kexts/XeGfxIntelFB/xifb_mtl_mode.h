// Display 14 Pipe A eDP operating point. Values are computed without touching MMIO.
#pragma once

#include "xifb_dsc.h"

struct XifbMtlMode {
    XifbDscProgram dsc;
    uint32_t hTotal, hSync, vTotal, vSync;
    uint32_t dataM, dataN, linkM, linkN;
    uint32_t symbolClockKHz;
};

static inline uint32_t xifbMtlTimingPair(uint32_t first, uint32_t last)
{
    return (last - 1u) << 16 | (first - 1u);
}

static inline void xifbMtlReuseGopDscHeight(XifbTiming &timing, const uint32_t (&readback)[12])
{
    // Require both GOP engines, the same RGB 8 bpc/DSC 1.1 stream and four
    // matching slices across the picture before inheriting the slice height.
    if (!timing.dscSliceWidth || timing.hActive / timing.dscSliceWidth != 4 ||
        (readback[0] & 0x40000000u) == 0 || (readback[1] & 0x80008000u) != 0x80008000u)
        return;
    const uint32_t pic = timing.hActive / 2u << 16 | timing.vActive;
    const uint32_t width = timing.dscSliceWidth;
    const uint32_t height = readback[5] & 0xffffu;
    if (readback[2] != 0x3a811u || readback[2] != readback[7] ||
        readback[3] != timing.dscBppX16 || readback[3] != readback[8] ||
        readback[4] != pic || readback[4] != readback[9] ||
        readback[5] != readback[10] || (readback[5] >> 16) != width ||
        !height || height % 2u || timing.vActive % height)
        return;
    const uint32_t chunk = (timing.vActive / height) << 20 | (2u << 16) | width;
    if (readback[6] == chunk && readback[11] == chunk)
        timing.dscSliceHeight = static_cast<uint16_t>(height);
}

// The firmware uses 64-symbol TUs, fixed N values and the legacy 8b/10b symbol clock.
static inline bool xifbBuildMtlMode(const XifbTiming &t, const uint8_t (&caps)[16], uint32_t symbolClockKHz,
                                    uint8_t lanes, XifbMtlMode &out, uint8_t bpc = 8)
{
    if (!symbolClockKHz || (lanes != 1 && lanes != 2 && lanes != 4) ||
        !t.pixelClock || t.pixelClock > 2700000000ull || t.dscBppX16 != 128 ||
        t.hActive + static_cast<uint64_t>(t.hBlanking) > 65536u ||
        t.vActive + static_cast<uint64_t>(t.vBlanking) > 65536u ||
        static_cast<uint64_t>(t.hSyncOffset) + t.hSyncPulseWidth > t.hBlanking ||
        static_cast<uint64_t>(t.vSyncOffset) + t.vSyncPulseWidth > t.vBlanking ||
        !t.hSyncPulseWidth || !t.vSyncPulseWidth)
        return false;

    const uint64_t linkClock = 1000ull * symbolClockKHz;
    const uint64_t payload = linkClock * lanes * 8u;
    const uint64_t stream = t.pixelClock * t.dscBppX16;
    constexpr uint32_t dataN = 0x800000u;
    constexpr uint32_t linkN = 0x80000u;
    if (!stream || stream >= payload * 16u) return false;
    const uint64_t dataM = (stream * dataN + payload * 8u) / (payload * 16u);
    const uint64_t linkM = (t.pixelClock * linkN + linkClock / 2u) / linkClock;
    if (!dataM || dataM >= dataN || !linkM || linkM > 0xffffffu ||
        !xifbBuildDscProgram(t, caps, out.dsc, bpc))
        return false;

    const uint32_t hSyncStart = t.hActive + t.hSyncOffset;
    const uint32_t vSyncStart = t.vActive + t.vSyncOffset;
    out.hTotal = xifbMtlTimingPair(t.hActive, t.hActive + t.hBlanking);
    out.hSync = xifbMtlTimingPair(hSyncStart, hSyncStart + t.hSyncPulseWidth);
    out.vTotal = xifbMtlTimingPair(t.vActive, t.vActive + t.vBlanking);
    out.vSync = xifbMtlTimingPair(vSyncStart, vSyncStart + t.vSyncPulseWidth);
    out.dataM = (63u << 25) | static_cast<uint32_t>(dataM);
    out.dataN = dataN;
    out.linkM = static_cast<uint32_t>(linkM);
    out.linkN = linkN;
    out.symbolClockKHz = symbolClockKHz;
    return true;
}
