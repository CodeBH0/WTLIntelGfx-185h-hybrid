// Switch the existing Pipe A scanout while retaining the GOP DSC/PPS stream.
#pragma once

#include "xifb_mtl_link.h"
#include "xifb_mtl_cdclk.h"
#include "xifb_mtl_mode.h"

struct XifbMtlScanout {
    uint32_t timing[10];
    uint32_t linetime;
    XifbC10Pll pll;
    XifbMtlCdclk cdclk;
};

constexpr uint32_t xifbMtlTimingRegs[] = {
    0x60000, 0x60004, 0x60008, 0x6000c, 0x60010, 0x60014,
    0x60030, 0x60034, 0x60040, 0x60044
};

enum class XifbMtlScanoutResult { applied, invalidState, cdclkTooLow, restored, restoreFailed };

template <typename Port>
XifbMtlScanout xifbMtlReadScanout(Port &port, const XifbC10Pll &pll)
{
    XifbMtlScanout saved {};
    for (unsigned i = 0; i < sizeof xifbMtlTimingRegs / sizeof xifbMtlTimingRegs[0]; ++i)
        saved.timing[i] = port.read(xifbMtlTimingRegs[i]);
    saved.linetime = port.read(0x45270);
    saved.pll = pll;
    saved.cdclk = xifbMtlReadCdclk(port);
    return saved;
}

static inline XifbMtlScanout xifbMtlHighScanout(const XifbMtlMode &mode, const XifbMtlScanout &boot,
                                                uint64_t pixelClockHz = 0)
{
    // GOP HBLANK/VBLANK use total in the upper and blank start in the lower half.
    const uint32_t hBlank = (mode.hTotal & 0xffff0000u) | (boot.timing[1] & 0xffffu);
    const uint32_t vBlank = (mode.vTotal & 0xffff0000u) | (boot.timing[4] & 0xffffu);
    const uint32_t hTotalPixels = (mode.hTotal >> 16) + 1u;
    const uint32_t lt = pixelClockHz
        ? static_cast<uint32_t>((8000000ull * hTotalPixels + pixelClockHz - 1ull) / pixelClockHz)
        : (boot.linetime & 0x1ffu);
    const uint32_t linetime = (boot.linetime & ~0x1ffu) | (lt > 0x1ffu ? 0x1ffu : lt);
    return {{mode.hTotal, hBlank, mode.hSync, mode.vTotal, vBlank, mode.vSync,
             mode.dataM, mode.dataN, mode.linkM, mode.linkN},
            linetime, xifbC10Hbr3(), xifbMtlHighCdclk(boot.cdclk)};
}

template <typename Port>
XifbMtlScanoutResult xifbMtlSwitchScanout(Port &port, const XifbMtlScanout &target,
                                        const XifbC10Pll &currentPll, uint64_t pixelClockHz,
                                        uint32_t refresh16, uint32_t previousRefresh16, uint32_t &measured16)
{
    constexpr uint32_t pipe = 0x70008, ddi = 0x64000, func = 0x60400, transport = 0x60540;
    constexpr uint32_t plane = 0x70180, surface = 0x7019c, cursor = 0x70080, cursorBase = 0x70084;
    constexpr uint32_t enable = 1u << 31, active = 1u << 30;
    const uint32_t pipeConfig = port.read(pipe), funcConfig = port.read(func);
    const uint32_t ddiConfig = port.read(ddi), transportConfig = port.read(transport);
    const uint32_t oldRate = xifbC10DpClockKHz(currentPll);
    const uint32_t newRate = xifbC10DpClockKHz(target.pll);
    if ((pipeConfig & (enable | active)) != (enable | active) || !(funcConfig & enable) ||
        !(ddiConfig & enable) || !(transportConfig & enable) || !refresh16 || !previousRefresh16 ||
        !oldRate || !newRate || port.read(0x64030) != oldRate)
        return XifbMtlScanoutResult::invalidState;

    // The existing stream uses two VDSC engines at one pixel per CDCLK per engine.
    // Feed a mode only when those engines are active and the actual CDCLK is sufficient.
    const uint32_t cdclkKHz = ((target.cdclk.ctl & 0x7ffu) + 2u) * 500u;
    if ((port.read(0x78004) & 0x80008000u) != 0x80008000u)
        return XifbMtlScanoutResult::invalidState;
    if (pixelClockHz > 2000ull * cdclkKHz)
        return XifbMtlScanoutResult::cdclkTooLow;

    const auto original = xifbMtlReadScanout(port, currentPll);
    const uint32_t planeConfig = port.read(plane), cursorConfig = port.read(cursor);
    const uint32_t scanoutSurface = port.read(surface), scanoutCursor = port.read(cursorBase);

    auto enablePlanes = [&] {
        port.write(plane, planeConfig);
        port.write(surface, scanoutSurface);
        port.write(cursor, cursorConfig);
        port.write(cursorBase, scanoutCursor);
    };
    auto fail = [&](const char *stage, unsigned detail = 0) {
        port.modesetFailure(stage, detail);
        return false;
    };
    auto stop = [&](bool recovering) {
        port.write(cursor, cursorConfig & ~0x3fu);
        port.write(cursorBase, scanoutCursor);
        port.write(plane, planeConfig & ~enable);
        port.write(surface, scanoutSurface);
        if ((port.read(pipe) & active) && !port.waitVblank() && !recovering) return fail("plane blank");
        port.write(pipe, pipeConfig & ~(enable | active));
        if (!port.wait(pipe, active, 0, 50000)) return fail("pipe disable");
        port.write(func, funcConfig & ~enable);
        return true;
    };
    auto start = [&](const XifbMtlScanout &mode, uint32_t expectedHz16, bool recovering) {
        const bool raise = (mode.cdclk.ctl & 0x7ffu) > (port.read(0x46000) & 0x7ffu);
        if (raise && !xifbMtlDemand(port, mode.cdclk)) return fail("PM demand raise");
        if (raise && !xifbMtlProgramCdclk(port, mode.cdclk)) return fail("CDCLK raise");

        if (!xifbQuiesceMtlLink(port)) return fail("link quiesce");
        const uint32_t targetRate = xifbC10DpClockKHz(mode.pll);
        if (port.read(0x64030) != targetRate &&
            xifbC10SwitchClock(port, mode.pll) != XifbC10ClockResult::applied)
            return fail("C10 clock switch", targetRate);
        if (!raise && !xifbMtlProgramCdclk(port, mode.cdclk)) return fail("CDCLK apply");

        for (unsigned i = 0; i < sizeof xifbMtlTimingRegs / sizeof xifbMtlTimingRegs[0]; ++i)
            port.write(xifbMtlTimingRegs[i], mode.timing[i]);
        port.write(0x45270, mode.linetime);

        const auto link = xifbTrainMtlLink(port, mode.pll, ddiConfig, transportConfig, funcConfig);
        if (link != XifbMtlLinkResult::trained) return fail("link training", static_cast<unsigned>(link));

        port.write(pipe, pipeConfig & ~active);
        if (!port.wait(pipe, active, active, 50000)) return fail("pipe enable");
        enablePlanes();
        measured16 = port.refresh16();
        const uint32_t error = expectedHz16 > measured16 ? expectedHz16 - measured16 : measured16 - expectedHz16;
        if (error > expectedHz16 / 40u) return fail("frame counter", measured16);
        // A stuck PM request must not prevent restarting the original scanout.
        if (!raise) {
            if (!recovering && !xifbMtlDemand(port, mode.cdclk)) return fail("PM demand apply");
            if (recovering && !xifbMtlDemand(port, mode.cdclk)) fail("rollback PM demand");
        }
        return true;
    };

    if (!stop(false)) {
        // Clock, link and timings have not been changed. Reinstate the running
        // firmware pipe and its planes without forcing a second stop.
        port.write(pipe, pipeConfig & ~active);
        enablePlanes();
        if (port.wait(pipe, active, active, 50000)) {
            measured16 = port.refresh16();
            const uint32_t error = measured16 > previousRefresh16 ? measured16 - previousRefresh16 : previousRefresh16 - measured16;
            if (error <= previousRefresh16 / 40u) return XifbMtlScanoutResult::restored;
        }
        fail("rollback original pipe");
        return XifbMtlScanoutResult::restoreFailed;
    }
    if (start(target, refresh16, false)) return XifbMtlScanoutResult::applied;
    if (stop(true) && start(original, previousRefresh16, true)) return XifbMtlScanoutResult::restored;
    return XifbMtlScanoutResult::restoreFailed;
}
