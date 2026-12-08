// Meteor Lake 38.4 MHz display core clock and PM demand handshake.
#pragma once

#include <stdint.h>

struct XifbMtlCdclk {
    uint32_t ctl, pll, squash, demand0, demand1;
};

template <typename Port>
XifbMtlCdclk xifbMtlReadCdclk(Port &port)
{
    return {port.read(0x46000), port.read(0x46070), port.read(0x46008),
            port.read(0x45230), port.read(0x45234) & 0x7fffffffu};
}

static inline XifbMtlCdclk xifbMtlHighCdclk(const XifbMtlCdclk &boot)
{
    XifbMtlCdclk target = boot;
    // CD2X divider 1 and no pipe sync, the other control bits remain from GOP.
    target.ctl = (boot.ctl & ~0x00f807ffu) | 0x00380518u;
    target.pll = 0xc0000022u; // 38.4 MHz * 34 / 2 = 652.8 MHz.
    target.squash = 0;
    const uint32_t voltage = (boot.demand0 >> 12) & 7u;
    target.demand0 = (boot.demand0 & ~(7u << 12)) | ((voltage > 3u ? voltage : 3u) << 12);
    const uint32_t cdMHz = (boot.demand1 >> 20) & 0x7ffu;
    const uint32_t ddiMHz = (boot.demand1 >> 8) & 0x7ffu;
    const uint32_t plls = boot.demand1 & 7u;
    target.demand1 = (boot.demand1 & ~0x7ff7ff07u) |
                    ((cdMHz > 653u ? cdMHz : 653u) << 20) |
                    ((ddiMHz > 810u ? ddiMHz : 810u) << 8) | (plls > 2u ? plls : 2u);
    return target;
}

template <typename Port>
bool xifbMtlDemand(Port &port, const XifbMtlCdclk &target)
{
    constexpr uint32_t request = 1u << 31, inFlight = 1u << 26;
    const auto idle = [&] {
        return port.wait(0x45234, request, 0, 10000) && port.wait(0x46440, inFlight, 0, 10000);
    };
    if (!idle()) return false;
    if (port.read(0x45230) == target.demand0 && port.read(0x45234) == target.demand1) return true;
    port.write(0x45230, target.demand0);
    port.write(0x45234, target.demand1);
    port.write(0x45234, target.demand1 | request);
    return idle() && port.read(0x45230) == target.demand0 && port.read(0x45234) == target.demand1;
}

template <typename Port>
bool xifbMtlProgramCdclk(Port &port, const XifbMtlCdclk &target)
{
    constexpr uint32_t enabled = 1u << 31, lock = 1u << 30;
    constexpr uint32_t ctl = 0x46000, pll = 0x46070, squash = 0x46008;
    if ((port.read(0x51004) & (7u << 29)) != (2u << 29)) return false;
    if ((port.read(0x70008) | port.read(0x71008) | port.read(0x72008) | port.read(0x73008)) & (enabled | lock))
        return false;
    if (port.read(pll) == target.pll && port.read(ctl) == target.ctl && port.read(squash) == target.squash) return true;

    // All pipes are stopped, so use the full disable/enable sequence instead of
    // a live PLL crawl. Leave the old clock selected until the new PLL locks.
    port.write(squash, 0);
    port.write(pll, port.read(pll) & ~enabled);
    if (!port.wait(pll, lock, 0, 2000)) return false;
    port.write(pll, target.pll & ~(enabled | lock));
    port.write(pll, target.pll & ~lock);
    if (!port.wait(pll, lock, lock, 2000)) return false;
    port.write(squash, target.squash);
    port.write(ctl, target.ctl);
    return port.read(pll) == target.pll && port.read(ctl) == target.ctl && port.read(squash) == target.squash;
}
